// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CF-D job D red-test rig (tests only; p3-audit\cf-d-spec.md "ADDENDUM 1", contract "Red D"), shared by
// DebandRgbSharedProductsTests.cpp and DebandRebasedSlotPlanesTests.cpp: limited-range 10-bit RGB pictures (banded stairs, grain,
// texture, letterbox bars, BTB / WTW patches) on rgba16, a read-back of ANY sampleable plane (a compute copy into rgba32f, so the
// re-base stage's own textures, which need not be blittable, can be read), the debander parameters of the CF-D red tests, the
// 953515e85 split scale, the measure against the private-path oracle (GrainModel::DebandSplit) and the BTB / WTW predicate.
// Include after CropVariantE3bRig.h (same anonymous namespace convention: one copy per test file).
#pragma once

#include <VP-V/tests/support/CropVariantE3bRig.h>
#include <VP-V/tests/support/GrainReferenceModel.h>
#include <VP-V/core/vprenderer/GrainPreserve.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		// 10-bit limited range: nominal black and white codes (BT.709 / BT.2020 limited range, 10 bits).
		constexpr int kBlack10 = 64, kWhite10 = 940;
		constexpr int kBtbCode = 40, kWtwCode = 1000;   // a patch below black and one above white (both kept by the chain)

		// One RGB picture: 10-bit codes per channel, row-major w x h.
		struct RgbPic
		{
			int w = 0, h = 0;
			std::array<std::vector<int>, 3> c;
			int& at(int ch, int x, int y) { return c[size_t(ch)][static_cast<size_t>(y) * w + x]; }
			int at(int ch, int x, int y) const { return c[size_t(ch)][static_cast<size_t>(y) * w + x]; }
		};

		// The rows / columns of the patches and of the banded (stairs, no texture, no patch) region in a kW x kH picture.
		struct PicLayout
		{
			int bar = 0;                  // bar rows top and bottom (0 = no bars)
			int patchY0 = 0, patchY1 = 0; // BTB patch cols [16, 64), WTW patch cols [80, 128), rows [patchY0, patchY1)
			int bandY0 = 0, bandY1 = 0;   // banded region: cols [0, kW / 2), rows [bandY0, bandY1)
		};

		PicLayout LayoutFor(int bar, bool patches)
		{
			PicLayout l;
			l.bar = bar;
			l.patchY0 = patches ? bar + 8 : 0;
			l.patchY1 = patches ? bar + 40 : 0;
			l.bandY0 = patches ? bar + 48 : bar;
			l.bandY1 = kH - bar;
			return l;
		}

		bool InBtbPatch(const PicLayout& l, int x, int y) { return y >= l.patchY0 && y < l.patchY1 && x >= 16 && x < 64; }
		bool InWtwPatch(const PicLayout& l, int x, int y) { return y >= l.patchY0 && y < l.patchY1 && x >= 80 && x < 128; }

		// Stairs of 4 codes every 16 px (the banding), white grain (sigma 2 codes, its own draw per channel), a +-6 checker texture on the
		// right half; `gray` = the same codes in R, G and B (one draw), else R rises, G falls and B rises down the rows. Bars (code
		// kBtbCode) and the BTB / WTW patches per `l`.
		RgbPic MakeRgbPic(unsigned seed, bool gray, const PicLayout& l)
		{
			RgbPic p;
			p.w = kW;
			p.h = kH;
			for (auto& ch : p.c)
				ch.assign(static_cast<size_t>(kW) * kH, kBtbCode);
			std::mt19937 rng(seed);
			std::normal_distribution<double> grain(0.0, 2.0);
			for (int y = l.bar; y < kH - l.bar; ++y)
				for (int x = 0; x < kW; ++x)
				{
					const double texture = x >= kW / 2 ? (((x / 3 + y / 3) % 2) ? 6.0 : -6.0) : 0.0;
					const double stair = 4.0 * (x / 16);
					const double base[3] = { 300.0 + stair, gray ? 300.0 + stair : 520.0 - stair, gray ? 300.0 + stair : 420.0 + 4.0 * (y / 16) };
					double patch = -1.0;
					if (InBtbPatch(l, x, y))
						patch = kBtbCode;
					else if (InWtwPatch(l, x, y))
						patch = kWtwCode;
					const double shared = grain(rng);
					for (int ch = 0; ch < 3; ++ch)
					{
						const double g = gray ? shared : (ch == 0 ? shared : grain(rng));
						const double v = (patch >= 0.0 ? patch : base[ch] + texture) + g;
						p.at(ch, x, y) = (std::max)(4, (std::min)(1019, static_cast<int>(std::lround(v))));
					}
				}
			return p;
		}

		// rgba16 unorm, codes MSB-aligned (code << 6), alpha 1.
		pl_tex UploadRgb(World& w, const RgbPic& p)
		{
			std::vector<uint16_t> raw(static_cast<size_t>(p.w) * p.h * 4u, 65535u);
			for (size_t i = 0; i < static_cast<size_t>(p.w) * p.h; ++i)
				for (size_t ch = 0; ch < 3; ++ch)
					raw[i * 4u + ch] = static_cast<uint16_t>(p.c[ch][i] << 6);
			pl_tex_params tp{};
			tp.w = p.w;
			tp.h = p.h;
			tp.format = pl_find_named_fmt(w.gpu, "rgba16");
			tp.sampleable = true;
			tp.blit_src = true;
			tp.initial_data = raw.data();
			pl_tex t = pl_tex_create(w.gpu, &tp);
			Assert::IsNotNull(t, L"rgba16 upload");
			return t;
		}

		// A limited-range 10-bit (MSB-aligned in 16) R'G'B' frame tagged with `color` (its primaries are the frame's colour system).
		pl_frame RgbFrame(pl_tex tex, const pl_color_space& color)
		{
			pl_frame f{};
			f.num_planes = 1;
			f.planes[0].texture = tex;
			f.planes[0].components = 3;
			f.planes[0].component_mapping[0] = PL_CHANNEL_R;
			f.planes[0].component_mapping[1] = PL_CHANNEL_G;
			f.planes[0].component_mapping[2] = PL_CHANNEL_B;
			f.repr.sys = PL_COLOR_SYSTEM_RGB;
			f.repr.levels = PL_COLOR_LEVELS_LIMITED;
			f.repr.bits.sample_depth = 16;
			f.repr.bits.color_depth = 10;
			f.repr.bits.bit_shift = 6;
			f.color = color;
			return f;
		}

		pl_color_space Bt2020Sdr()
		{
			pl_color_space c = pl_color_space_bt709;
			c.primaries = PL_COLOR_PRIM_BT_2020;
			return c;
		}

		// Every texel of a sampleable texture as rgba floats (sampled values: unorm16 -> [0, 1]), through a compute copy into a storable
		// rgba32f texture (the re-base stage's textures and the debander's outputs need not be blittable).
		std::vector<float> TexelsRgba(World& w, pl_tex tex)
		{
			Assert::IsTrue(tex != nullptr && tex->params.sampleable, L"a sampleable plane to read back");
			pl_tex_params tp{};
			tp.w = tex->params.w;
			tp.h = tex->params.h;
			tp.format = VpvGpu::StorableLike(w.gpu, pl_find_named_fmt(w.gpu, "rgba32f"));
			tp.storable = true;
			tp.sampleable = true;
			tp.blit_src = true;
			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexGuard()
				{
					if (tex && gpu)
						pl_tex_destroy(gpu, &tex);
				}
				TexGuard(const TexGuard&) = delete;
				TexGuard& operator=(const TexGuard&) = delete;
			};
			TexGuard dstGuard(w.gpu, pl_tex_create(w.gpu, &tp));
			pl_tex dst = dstGuard.tex;
			Assert::IsTrue(dst != nullptr && dst->params.format->texel_size == 16, L"rgba32f read-back texture");
			std::vector<pl_shader_desc> desc;
			desc.push_back(VpvGpu::Sampled("src", tex, false));
			desc.push_back(VpvGpu::Storage("dst", dst));
			static const char* const kBody = "ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
				"if (p.x < imageSize(dst).x && p.y < imageSize(dst).y)\n"
				"    imageStore(dst, p, texelFetch(src, p, 0));\n";
			const VpvGpu::PassStatus st = VpvGpu::PassDetailed(w.dispatch, "cf-d red d: read back", "", kBody, desc.data(),
				static_cast<int>(desc.size()), nullptr, 0, (tp.w + 15) / 16, (tp.h + 15) / 16);
			Assert::IsTrue(st == VpvGpu::PassStatus::Ok, L"the read-back copy ran");
			const std::vector<uint8_t> bytes = RawBytes(w.gpu, dst);
			std::vector<float> v(bytes.size() / sizeof(float));
			std::memcpy(v.data(), bytes.data(), bytes.size());
			return v;
		}

		// 10-bit codes of channel `ch` of a plane holding MSB-aligned 16-bit samples (unorm16, or a float copy of their sampled values).
		std::vector<double> ChannelCodes(World& w, pl_tex tex, int ch)
		{
			const std::vector<float> v = TexelsRgba(w, tex);
			std::vector<double> c(v.size() / 4u);
			for (size_t i = 0; i < c.size(); ++i)
				c[i] = static_cast<double>(v[i * 4u + size_t(ch)]) * 65535.0 / 64.0;
			return c;
		}

		VpDebander::Params DebandParamsD(VpSkeleton::SkeletonMemo* memo, uint64_t seq, double fieldScale = 1.0)
		{
			VpDebander::Params p;
			p.thresholdCodes = DebandRun::Threshold();   // VpDebander::Strength(8, 10, 1, true): 1.5 x 2^(10 - 8) = 6 codes
			p.colorDepth = 10;
			p.radiusScale = 1.0;
			p.grainGuard = true;
			p.grainSplit = true;
			p.memo = memo;
			p.sequence = seq;
			p.fieldScale = fieldScale;
			return p;
		}

		std::string ReasonsOf(const VpDebander::Module& m)
		{
			return "grain guard [" + m.LastGrainGuardFallback() + "] band memo [" + m.LastBandMemoFallback() + "]";
		}

		// The luma split scale of 953515e85 (VpDebander.cpp :1012-1018, unchanged by CF-D A): the lane P10 scale BlockSizeFor(h) / 16
		// below 1080 picture lines, else the larger of it and GrainPreserve::GrainScale(lines).
		double SplitScale953(double radiusScale, int h)
		{
			const double planeLines = 1080.0 * radiusScale;
			const double laneScale = static_cast<double>(RegionEvidence::BlockSizeFor(h)) / 16.0;
			return planeLines < 1080.0 ? laneScale : (std::max)(GrainPreserve::GrainScale(planeLines), laneScale);
		}

		GrainModel::Image ImageOfCodes(const std::vector<int>& codes, int w, int h)
		{
			GrainModel::Image img(w, h);
			for (size_t i = 0; i < img.v.size(); ++i)
				img.v[i] = codes[i];
			return img;
		}

		GrainModel::Image ImageOfCodes(const std::vector<double>& codes, int w, int h)
		{
			GrainModel::Image img(w, h);
			for (size_t i = 0; i < img.v.size(); ++i)
				img.v[i] = codes[i];
			return img;
		}

		// max / mean |served - oracle| in codes over rows [y0, y1); logged; bound = the deband threshold (prepair-e3b-api.md INTEGRATOR
		// DECISIONS, Lead 2 rule: "bound = the deband threshold, no tighter claim"; CF-D ADDENDUM 1 Red D: the same bound).
		void MeasureVsPrivatePath(const std::vector<double>& served, const GrainModel::Image& oracle, int w, int y0, int y1, double thr,
			const std::string& what)
		{
			double maxDiff = 0.0, sum = 0.0;
			for (int y = y0; y < y1; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double d = std::fabs(served[static_cast<size_t>(y) * w + x] - oracle.at(x, y));
					maxDiff = (std::max)(maxDiff, d);
					sum += d;
				}
			const double mean = sum / (static_cast<double>(w) * (y1 - y0));
			const std::string line = "CF-D R-D2 " + what + ": shared path vs the private-path oracle max " + std::to_string(maxDiff)
				+ " mean " + std::to_string(mean) + " codes (bound = deband threshold " + std::to_string(thr) + ")";
			Logger::WriteMessage(line.c_str());
			Assert::IsTrue(maxDiff <= thr, ExtendedRangeGpuProbe::ToWide(line).c_str());
		}

		// Pixels of rows [y0, y1), cols [x0, x1) whose output differs from the source code (source: whole codes, or read-back codes).
		// Uses derived 0.5 UNORM16 ULP tolerance in 10-bit code units (0.5 / 65535 normalized * 65535 / 64 = 0.5 / 64.0 = 1/128 code):
		// absorbs hardware UNORM16 -> FP32 readback rounding on RTX 3050 Ti while still catching every 1-LSB UNORM16 change (1/64 code).
		template <typename Src>
		int ChangesIn(const std::vector<double>& out, const std::vector<Src>& src, int w, int x0, int x1, int y0, int y1)
		{
			constexpr double kHalfUnorm16CodeTol = 0.5 / 64.0;
			int n = 0;
			for (int y = y0; y < y1; ++y)
				for (int x = x0; x < x1; ++x)
					n += std::fabs(out[static_cast<size_t>(y) * w + x] - static_cast<double>(src[static_cast<size_t>(y) * w + x])) > kHalfUnorm16CodeTol ? 1 : 0;
			return n;
		}

		// BTB / WTW carried (rule 16): over every source pixel below black (< kBlack10) or above white (> kWhite10) inside rows
		// [y0, y1), the output moved by at most the deband threshold (the debander only averages taps within the threshold of the pixel's
		// own value, so a clip to the nominal range - 24 codes at kBtbCode, 60 at kWtwCode - cannot hide in it), and the output still
		// holds codes below black and above white. `why` says which part failed.
		template <typename Src>
		bool BtbWtwKept(const std::vector<double>& out, const std::vector<Src>& src, int w, int y0, int y1, double thr, std::string& why)
		{
			int below = 0, above = 0, outBelow = 0, outAbove = 0;
			double worst = 0.0;
			for (int y = y0; y < y1; ++y)
				for (int x = 0; x < w; ++x)
				{
					const size_t i = static_cast<size_t>(y) * w + x;
					if (src[i] >= kBlack10 && src[i] <= kWhite10)
						continue;
					(src[i] < kBlack10 ? below : above) += 1;
					worst = (std::max)(worst, std::fabs(out[i] - static_cast<double>(src[i])));
					outBelow += out[i] < kBlack10 ? 1 : 0;
					outAbove += out[i] > kWhite10 ? 1 : 0;
				}
			why = "source below black " + std::to_string(below) + " / above white " + std::to_string(above) + "; output below black "
				+ std::to_string(outBelow) + " / above white " + std::to_string(outAbove) + "; worst move " + std::to_string(worst)
				+ " codes (bound " + std::to_string(thr) + ")";
			return below > 0 && above > 0 && worst <= thr && outBelow > 0 && outAbove > 0;
		}

		// The source clamped to the nominal range (the negative control of BtbWtwKept: a clip must be caught).
		template <typename Src>
		std::vector<double> ClampedToNominal(const std::vector<Src>& src)
		{
			std::vector<double> c(src.size());
			for (size_t i = 0; i < src.size(); ++i)
				c[i] = (std::max)(static_cast<double>(kBlack10), (std::min)(static_cast<double>(kWhite10), static_cast<double>(src[i])));
			return c;
		}
	}
}
