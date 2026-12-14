// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/OutputHookOrder.h>
#include <VP-V/modules/control/diagnostics/FrameStamp.h>
#include <VP-V/modules/control/diagnostics/FrameStampShader.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// vp-stamp/1 (FrameStamp.h is the format's single source of truth; tools/framestamp/framestamp.py
// mirrors it). The golden literals below are IDENTICAL to test_framestamp.py's.
namespace
{
	namespace FS = VpFrameStamp;
	using FS::Corner;

	struct GoldenWord { int kind; int aux; uint32_t index; uint64_t word; };
	const GoldenWord kGolden[] = {
		{ 0, 0, 0u, 0xA50000000000AC39ull },
		{ 0, 4, 1u, 0xA50400000001351Eull },
		{ 1, 5, 0xFFFFFFFFu, 0xA545FFFFFFFF07C9ull },
		{ 1, 63, 0x12345678u, 0xA57F12345678606Aull },
		{ 0, 63, 0xDEADBEEFu, 0xA53FDEADBEEF0179ull },
		{ 1, 0, 1u, 0xA54000000001AD70ull },
	};
	// FNV-1a 64 of the little-endian uint16 bytes: 480x270 10-bit limited, flat 64, source stamp (0, 3, 0x01020304).
	const uint64_t kGoldenFrameHash = 0x2A42BB6007F3FDB5ull;

	const int kHeights[] = { 270, 720, 1080, 2160, 541, 999 };

	int WidthFor(int h) { return (h * 16 + 8) / 9; }

	struct Frame
	{
		int w = 0, h = 0;
		std::vector<uint16_t> p;
		Frame(int width, int height, uint16_t fill) : w(width), h(height), p(size_t(width) * height, fill) {}
		uint16_t& at(int x, int y) { return p[size_t(y) * w + x]; }
		uint16_t at(int x, int y) const { return p[size_t(y) * w + x]; }
	};

	Frame MakeFrame(int h, int depth, bool full, Corner corner, uint64_t word, int w = 0, int bg = -1)
	{
		if (w == 0) w = WidthFor(h);
		uint32_t black, white;
		FS::Levels(depth, full, black, white);
		Frame f(w, h, static_cast<uint16_t>(bg < 0 ? black : bg));
		FS::Write(f.p.data(), w, h, w, depth, full, corner, word);
		return f;
	}

	FS::Result Decode(const Frame& f, int depth, Corner corner, double radius = FS::kDefaultRadius)
	{
		return FS::Decode(f.p.data(), f.w, f.h, f.w, depth, corner, radius);
	}

	Frame BilinearUp2(const Frame& s)
	{
		Frame o(s.w * 2, s.h * 2, 0);
		for (int y = 0; y < o.h; ++y)
			for (int x = 0; x < o.w; ++x)
			{
				const double sy = (y + 0.5) / 2 - 0.5, sx = (x + 0.5) / 2 - 0.5;
				const int y0 = std::max(0, std::min(s.h - 1, static_cast<int>(std::floor(sy))));
				const int x0 = std::max(0, std::min(s.w - 1, static_cast<int>(std::floor(sx))));
				const int y1 = std::min(s.h - 1, y0 + 1), x1 = std::min(s.w - 1, x0 + 1);
				const double fy = std::max(0.0, std::min(1.0, sy - std::floor(sy)));
				const double fx = std::max(0.0, std::min(1.0, sx - std::floor(sx)));
				const double top = s.at(x0, y0) * (1 - fx) + s.at(x1, y0) * fx;
				const double bot = s.at(x0, y1) * (1 - fx) + s.at(x1, y1) * fx;
				o.at(x, y) = static_cast<uint16_t>(std::floor(top * (1 - fy) + bot * fy + 0.5));
			}
		return o;
	}

	Frame BoxDown2(const Frame& s)
	{
		Frame o(s.w / 2, s.h / 2, 0);
		for (int y = 0; y < o.h; ++y)
			for (int x = 0; x < o.w; ++x)
				o.at(x, y) = static_cast<uint16_t>((s.at(2 * x, 2 * y) + s.at(2 * x + 1, 2 * y) +
					s.at(2 * x, 2 * y + 1) + s.at(2 * x + 1, 2 * y + 1) + 2) / 4);
		return o;
	}

	struct Hook { int id; };
}

namespace FrameStampTests_ns
{
	TEST_CLASS(FrameStampTests)
	{
	public:
		TEST_METHOD(CrcCheckValue)
		{
			const uint8_t text[] = { '1', '2', '3', '4', '5', '6', '7', '8', '9' };
			Assert::IsTrue(FS::Crc16(text, 9) == 0x29B1);
		}

		TEST_METHOD(GoldenWords)
		{
			for (const GoldenWord& g : kGolden)
				Assert::IsTrue(FS::Word(g.kind, g.aux, g.index) == g.word, L"golden word");
		}

		TEST_METHOD(GoldenFrameHash)
		{
			Frame f(480, 270, 64);
			FS::Write(f.p.data(), 480, 270, 480, 10, false, Corner::Source, FS::Word(0, 3, 0x01020304u));
			const uint64_t hash = FS::Fnv1a64(reinterpret_cast<const uint8_t*>(f.p.data()), f.p.size() * 2);
			Assert::IsTrue(hash == kGoldenFrameHash, L"golden frame hash");
		}

		TEST_METHOD(WordFieldsAndHiLo)
		{
			const uint64_t w = FS::Word(1, 5, 0xFFFFFFFFu);
			Assert::IsTrue(FS::WordHi(w) == 0xA545FFFFu);
			Assert::IsTrue(FS::WordLo(w) == 0xFFFF07C9u);
		}

		TEST_METHOD(RoundTripAllHeightsBothCorners)
		{
			for (int h : kHeights)
				for (int c = 0; c < 2; ++c)
				{
					const Corner corner = c == 0 ? Corner::Source : Corner::Output;
					const Frame f = MakeFrame(h, 10, false, corner, FS::Word(c, 17, 0xA5C3F00Du));
					const FS::Result r = Decode(f, 10, corner);
					Assert::IsTrue(r.found, L"found");
					Assert::IsTrue(r.kind == c && r.aux == 17 && r.index == 0xA5C3F00Du, L"fields");
					Assert::IsTrue(r.offsetX == 0.0 && r.offsetY == 0.0, L"no shift");
				}
		}

		TEST_METHOD(DepthsAndRanges)
		{
			for (int depth : { 8, 10, 12, 16 })
				for (int full = 0; full < 2; ++full)
				{
					const Frame f = MakeFrame(540, depth, full != 0, Corner::Source, FS::Word(0, 3, 12345u));
					const FS::Result r = Decode(f, depth, Corner::Source);
					Assert::IsTrue(r.found && r.index == 12345u, L"depth/range");
				}
			// 8-bit samples through the uint8_t writer.
			std::vector<uint8_t> y(960 * 540, 16);
			FS::Write(y.data(), 960, 540, 960, 8, false, Corner::Output, FS::Word(1, 1, 99u));
			const FS::Result r = FS::Decode(y.data(), 960, 540, 960, 8, Corner::Output);
			Assert::IsTrue(r.found && r.kind == 1 && r.index == 99u, L"uint8 writer");
		}

		TEST_METHOD(LimitedLevels)
		{
			uint32_t b, w;
			FS::Levels(10, false, b, w); Assert::IsTrue(b == 64 && w == 940);
			FS::Levels(8, false, b, w); Assert::IsTrue(b == 16 && w == 235);
			FS::Levels(12, false, b, w); Assert::IsTrue(b == 256 && w == 3760);
			FS::Levels(10, true, b, w); Assert::IsTrue(b == 0 && w == 1023);
		}

		TEST_METHOD(FieldExtremes)
		{
			for (int kind = 0; kind < 4; ++kind)
				for (int aux : { 0, 63 })
					for (uint32_t index : { 0u, 0xFFFFFFFFu })
					{
						const Frame f = MakeFrame(540, 10, false, Corner::Source, FS::Word(kind, aux, index));
						const FS::Result r = Decode(f, 10, Corner::Source);
						Assert::IsTrue(r.found && r.kind == kind && r.aux == aux && r.index == index, L"extremes");
					}
		}

		TEST_METHOD(ScaledUpAndDownStillDecodes)
		{
			const Frame src = MakeFrame(1080, 10, false, Corner::Output, FS::Word(1, 9, 777u));
			const Frame up = BilinearUp2(src);
			Assert::IsTrue(up.h == 2160);
			FS::Result r = Decode(up, 10, Corner::Output);
			Assert::IsTrue(r.found && r.aux == 9 && r.index == 777u, L"1080 -> 2160");
			const Frame big = MakeFrame(2160, 10, false, Corner::Source, FS::Word(0, 2, 4242u), 3840);
			r = Decode(BoxDown2(big), 10, Corner::Source);
			Assert::IsTrue(r.found && r.aux == 2 && r.index == 4242u, L"2160 -> 1080");
		}

		TEST_METHOD(ChromaIsIrrelevantPackedUyvy)
		{
			// UYVY: luma at odd bytes, pseudo-random chroma at even bytes: the decoder reads luma only.
			const Frame luma = MakeFrame(540, 8, false, Corner::Source, FS::Word(0, 3, 12345u), 960);
			std::vector<uint8_t> packed(size_t(960) * 2 * 540);
			uint32_t s = 12345u;
			for (int y = 0; y < 540; ++y)
				for (int x = 0; x < 960; ++x)
				{
					s = s * 1664525u + 1013904223u;
					packed[(size_t(y) * 960 + x) * 2] = static_cast<uint8_t>(s >> 24);
					packed[(size_t(y) * 960 + x) * 2 + 1] = static_cast<uint8_t>(luma.at(x, y));
				}
			const FS::Result r = FS::DecodeWith([&packed](int x, int y) { return static_cast<uint32_t>(packed[(size_t(y) * 960 + x) * 2 + 1]); },
				960, 540, 8, Corner::Source);
			Assert::IsTrue(r.found && r.index == 12345u, L"luma-only decode");
		}

		TEST_METHOD(CrcRejectsOneFlippedDataBit)
		{
			const Frame f = MakeFrame(540, 10, false, Corner::Source, FS::Word(0, 3, 12345u) ^ (1ull << 20));
			Assert::IsFalse(Decode(f, 10, Corner::Source).found);
		}

		TEST_METHOD(LowContrastIsRejected)
		{
			Frame f = MakeFrame(540, 10, false, Corner::Source, FS::Word(0, 3, 12345u));
			for (uint16_t& v : f.p)
				v = static_cast<uint16_t>(std::floor(64 + (v - 64) * 0.2 + 0.5));   // contrast 175 < 256
			Assert::IsFalse(Decode(f, 10, Corner::Source).found);
		}

		TEST_METHOD(ChangedLevelsStillDecode)
		{
			Frame f = MakeFrame(720, 10, false, Corner::Source, FS::Word(0, 3, 12345u));
			for (uint16_t& v : f.p)
				v = static_cast<uint16_t>(std::floor(v * 0.8 + 40 + 0.5));   // tone-mapped style scale + offset
			const FS::Result r = Decode(f, 10, Corner::Source);
			Assert::IsTrue(r.found && r.index == 12345u, L"scaled levels");
		}

		TEST_METHOD(SmallShiftIsFoundBySearchOnly)
		{
			const Frame f = MakeFrame(1080, 10, false, Corner::Source, FS::Word(0, 3, 12345u));
			Frame shifted(f.w, f.h, 64);
			for (int y = 0; y < f.h; ++y)
				for (int x = 0; x < f.w; ++x)
					shifted.at((x + 5) % f.w, (y + 3) % f.h) = f.at(x, y);
			const FS::Result r = Decode(shifted, 10, Corner::Source);
			Assert::IsTrue(r.found && r.index == 12345u, L"search finds the shift");
			Assert::IsTrue(r.offsetX != 0.0 || r.offsetY != 0.0);
			Assert::IsFalse(Decode(shifted, 10, Corner::Source, 0.0).found);
		}

		TEST_METHOD(PlainPictureHasNoStamp)
		{
			const Frame f(960, 540, 400);
			Assert::IsFalse(Decode(f, 10, Corner::Source).found);
		}

		TEST_METHOD(ShaderCpuReferenceEqualsWrite)
		{
			for (int h : { 270, 541, 720, 999, 1080 })
				for (int c = 0; c < 2; ++c)
				{
					const Corner corner = c == 0 ? Corner::Source : Corner::Output;
					const uint64_t word = FS::Word(1, 21, 0xDEADBEEFu);
					const int w = WidthFor(h);
					std::vector<uint8_t> plane(size_t(w) * h, 0);
					FS::Write(plane.data(), w, h, w, 8, true, corner, word);   // full range 8 bit: 0 / 255
					int x0, x1, y0, y1;
					FS::BlockRect(w, h, corner, x0, x1, y0, y1);
					for (int y = 0; y < h; ++y)
						for (int x = 0; x < w; ++x)
						{
							const double ref = FS::CpuReference(x, y, w, h, corner, word);
							const bool inBlock = x >= x0 && x < x1 && y >= y0 && y < y1;
							if (ref < 0.0)
								Assert::IsFalse(inBlock, L"reference says outside, writer painted");
							else
								Assert::IsTrue(plane[size_t(y) * w + x] == (ref == 1.0 ? 255 : 0), L"pixel differs");
						}
				}
		}

		TEST_METHOD(ShaderTextHasTheTwoDynamicUintParams)
		{
			const std::string text = FS::BuildShaderText();
			Assert::IsTrue(text.find("//!PARAM stamp_hi") != std::string::npos);
			Assert::IsTrue(text.find("//!PARAM stamp_lo") != std::string::npos);
			Assert::IsTrue(text.find("//!TYPE DYNAMIC uint") != std::string::npos);
			Assert::IsTrue(text.find("//!HOOK OUTPUT") != std::string::npos);
		}

		TEST_METHOD(OffMeansNoHookText)
		{
			Assert::IsTrue(FS::HookTextIfEnabled(false).empty());
			Assert::IsTrue(FS::HookTextIfEnabled(true) == FS::BuildShaderText());
		}

		TEST_METHOD(DebugSwitchIsTheEnvironmentVariableEqualToOne)
		{
			// TD-29: RAII guard guarantees VP_DEBUG_OUTPUT_STAMP is restored even on Assert::* throw.
			struct ScopedEnvVar
			{
				std::string name;
				std::string saved;
				bool had = false;
				explicit ScopedEnvVar(const char* n) : name(n)
				{
					char* old = nullptr;
					size_t len = 0;
					_dupenv_s(&old, &len, name.c_str());
					if (old)
					{
						saved = old;
						had = true;
						std::free(old);
					}
				}
				~ScopedEnvVar() { _putenv_s(name.c_str(), had ? saved.c_str() : ""); }
			} envGuard("VP_DEBUG_OUTPUT_STAMP");

			_putenv_s("VP_DEBUG_OUTPUT_STAMP", "");   // removes it
			Assert::IsFalse(FS::OutputStampEnabled());
			_putenv_s("VP_DEBUG_OUTPUT_STAMP", "0");
			Assert::IsFalse(FS::OutputStampEnabled());
			_putenv_s("VP_DEBUG_OUTPUT_STAMP", "1");
			Assert::IsTrue(FS::OutputStampEnabled());
		}

		// ---- OutputHookOrder::Kind::DebugStamp -------------------------------------------------------

		TEST_METHOD(DebugStampSortsAfterTheQuantiser)
		{
			using OutputHookOrder::Kind;
			using T = OutputHookOrder::Tagged<Hook>;
			std::vector<T> tagged = { { { 3 }, Kind::DebugStamp }, { { 2 }, Kind::Quantiser }, { { 1 }, Kind::OutputStage },
				{ { 0 }, Kind::EncodingRepair } };
			const std::vector<Hook> ordered = OutputHookOrder::Order(tagged);
			const int expected[] = { 0, 1, 2, 3 };
			for (size_t i = 0; i < 4; ++i)
				Assert::AreEqual(expected[i], ordered[i].id);
			// Even a quantiser-rank slot (the dither) stays before it.
			Assert::IsTrue(OutputHookOrder::Rank(T{ { 0 }, Kind::DebugStamp }) > OutputHookOrder::Rank(T{ { 0 }, Kind::Slot, PipelineSlots::Id::OutputDither }));
		}

		TEST_METHOD(NoOtherKindsRankChanged)
		{
			using OutputHookOrder::Kind;
			using T = OutputHookOrder::Tagged<Hook>;
			const auto rank = [](Kind k) { return OutputHookOrder::Rank(T{ { 0 }, k }); };
			Assert::AreEqual(0, rank(Kind::Other));
			Assert::AreEqual(100, rank(Kind::EncodingRepair));
			Assert::AreEqual(245, rank(Kind::UserPreOutput));
			Assert::AreEqual(248, rank(Kind::DejudderCache));
			Assert::AreEqual(300, rank(Kind::OutputStage));
			Assert::AreEqual(400, rank(Kind::Quantiser));
			Assert::AreEqual(500, rank(Kind::DebugStamp));
			Assert::AreEqual(247, OutputHookOrder::Rank(T{ { 0 }, Kind::Slot, PipelineSlots::Id::OutputCalibrationLut }));
			Assert::AreEqual(400, OutputHookOrder::Rank(T{ { 0 }, Kind::Slot, PipelineSlots::Id::OutputDither }));
		}

		TEST_METHOD(OrderWithoutDebugStampIsUnchanged)
		{
			using OutputHookOrder::Kind;
			using T = OutputHookOrder::Tagged<Hook>;
			// The same list and expectation as PipelineSkeletonTests.OutputHooksTakeTheCorrectedOrder.
			std::vector<T> tagged = {
				{ { 9 }, Kind::Quantiser },
				{ { 1 }, Kind::Slot, PipelineSlots::Id::ColourSdrToneShape },
				{ { 5 }, Kind::Slot, PipelineSlots::Id::OutputCalibrationLut },
				{ { 3 }, Kind::Slot, PipelineSlots::Id::DriveLedMeasure },
				{ { 4 }, Kind::Slot, PipelineSlots::Id::DriveLedCompensation },
				{ { 6 }, Kind::UserPreOutput },
				{ { 2 }, Kind::Slot, PipelineSlots::Id::ColourAppearance },
				{ { 7 }, Kind::DejudderCache },
				{ { 41 }, Kind::Slot, PipelineSlots::Id::DriveBlackLevel },
				{ { 0 }, Kind::EncodingRepair },
				{ { 99 }, Kind::Other },
				{ { 8 }, Kind::OutputStage },
			};
			const std::vector<Hook> ordered = OutputHookOrder::Order(tagged);
			const std::vector<int> expected = { 99, 0, 1, 2, 3, 4, 41, 6, 5, 7, 8, 9 };
			Assert::AreEqual(expected.size(), ordered.size());
			for (size_t i = 0; i < expected.size(); ++i)
				Assert::AreEqual(expected[i], ordered[i].id);
			// Adding a DebugStamp anywhere only appends it: the rest keeps exactly that order.
			tagged.insert(tagged.begin() + 3, T{ { 500 }, Kind::DebugStamp });
			const std::vector<Hook> withStamp = OutputHookOrder::Order(tagged);
			Assert::AreEqual(expected.size() + 1, withStamp.size());
			for (size_t i = 0; i < expected.size(); ++i)
				Assert::AreEqual(expected[i], withStamp[i].id);
			Assert::AreEqual(500, withStamp.back().id);
		}
	};

	// P8A-14 (PROD-8.2): Real D3D11/WARP compilation, render, download, and FrameStamp::Decode round-trip
	// of VpFrameStamp::BuildShaderText() across 8-bit, 10-bit, and 16-bit output targets and both ranges.
	TEST_CLASS(FrameStampShaderWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuShaderStampRoundTripsAcrossBitDepthsAndRanges)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuShaderStampRoundTripsAcrossBitDepthsAndRanges)
		{
			// TD-29: Null-initialize handles and declare Cleanup BEFORE any allocation.
			pl_log log = nullptr;
			pl_d3d11 d3d = nullptr;
			pl_renderer renderer = nullptr;
			const pl_hook* stampHook = nullptr;
			struct Cleanup {
				const pl_hook*& hook;
				pl_renderer& rend;
				pl_d3d11& dev;
				pl_log& lg;
				~Cleanup() {
					if (hook) pl_mpv_user_shader_destroy(&hook);
					if (rend) pl_renderer_destroy(&rend);
					if (dev) pl_d3d11_destroy(&dev);
					if (lg) pl_log_destroy(&lg);
				}
			} cleanup{ stampHook, renderer, d3d, log };
			struct ScopedPlTex {
				pl_gpu g = nullptr;
				pl_tex tex = nullptr;
				~ScopedPlTex() { if (g && tex) pl_tex_destroy(g, &tex); }
			};

			pl_log_params logParams{};
			logParams.log_level = PL_LOG_NONE;
			log = pl_log_create(PL_API_VER, &logParams);
			Assert::IsNotNull(log);
			std::string deviceName;
			const pl_d3d11_params d3dParams = ExtendedRangeGpuProbe::TestDeviceParams(&deviceName);
			d3d = pl_d3d11_create(log, &d3dParams);
			Assert::IsNotNull(d3d, L"WARP D3D11 libplacebo device must open");
			pl_gpu gpu = d3d->gpu;
			renderer = pl_renderer_create(log, gpu);
			Assert::IsNotNull(renderer);

			const std::string shaderText = FS::BuildShaderText();
			stampHook = pl_mpv_user_shader_parse(gpu, shaderText.c_str(), shaderText.size());
			Assert::IsNotNull(stampHook, L"FrameStamp BuildShaderText() must compile as a libplacebo user shader");

			const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE);
			auto findTargetFmt = [&](int bits, size_t texelSize) -> pl_fmt {
				for (int i = 0; i < gpu->num_formats; ++i)
				{
					pl_fmt f = gpu->formats[i];
					if (f->type == PL_FMT_UNORM && f->num_components == 4 && f->component_depth[0] == bits &&
						f->host_bits[0] == bits && f->texel_size == texelSize && (f->caps & caps) == caps)
						return f;
				}
				return nullptr;
			};

			struct TargetSpec { int bits; size_t texelSize; pl_fmt fmt; };
			const TargetSpec targets[] = {
				{ 8, 4, findTargetFmt(8, 4) },
				{ 10, 4, findTargetFmt(10, 4) },
				{ 16, 8, findTargetFmt(16, 8) },
			};

			pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(srcFmt);

			const int heights[] = { 270, 541 };   // integer u=1.0 and fractional u=541/270
			const uint64_t word = FS::Word(FS::kKindOutput, 27, 0x13579BDFu);
			for (int i = 0; i < stampHook->num_parameters; ++i)
			{
				if (std::strcmp(stampHook->parameters[i].name, "stamp_hi") == 0)
					stampHook->parameters[i].data->u = FS::WordHi(word);
				else if (std::strcmp(stampHook->parameters[i].name, "stamp_lo") == 0)
					stampHook->parameters[i].data->u = FS::WordLo(word);
			}

			int testedConfigs = 0;
			for (const TargetSpec& ts : targets)
			{
				Assert::IsNotNull(ts.fmt, L"WARP must support 8/10/16-bit RGBA UNORM renderable+readable target");
				for (int h : heights)
				{
					const int w = static_cast<int>(std::floor(h * 16.0 / 9.0 + 0.5)) & ~1;
					std::vector<uint8_t> srcData(static_cast<size_t>(w) * h * 4, 128u);
					pl_tex_params sp{};
					sp.w = w; sp.h = h; sp.format = srcFmt; sp.sampleable = true; sp.initial_data = srcData.data();
					ScopedPlTex srcTexGuard{ gpu, pl_tex_create(gpu, &sp) };
					pl_tex srcTex = srcTexGuard.tex;
					Assert::IsNotNull(srcTex);

					pl_tex_params tp{};
					tp.w = w; tp.h = h; tp.format = ts.fmt; tp.renderable = true; tp.host_readable = true;
					tp.blit_dst = (ts.fmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
					ScopedPlTex dstTexGuard{ gpu, pl_tex_create(gpu, &tp) };
					pl_tex dstTex = dstTexGuard.tex;
					Assert::IsNotNull(dstTex);

					for (bool fullRange : { true, false })
					{
						pl_frame img{};
						img.num_planes = 1;
						img.planes[0].texture = srcTex;
						img.planes[0].components = 3;
						for (int c = 0; c < 3; ++c) img.planes[0].component_mapping[c] = c;
						img.repr.sys = PL_COLOR_SYSTEM_RGB;
						img.repr.levels = PL_COLOR_LEVELS_FULL;
						img.repr.bits.sample_depth = 8; img.repr.bits.color_depth = 8;
						img.color.primaries = PL_COLOR_PRIM_BT_709;
						img.color.transfer = PL_COLOR_TRC_GAMMA22;

						pl_frame out{};
						out.num_planes = 1;
						out.planes[0].texture = dstTex;
						out.planes[0].components = 3;
						for (int c = 0; c < 3; ++c) out.planes[0].component_mapping[c] = c;
						out.repr.sys = PL_COLOR_SYSTEM_RGB;
						out.repr.levels = fullRange ? PL_COLOR_LEVELS_FULL : PL_COLOR_LEVELS_LIMITED;
						out.repr.bits.sample_depth = ts.bits; out.repr.bits.color_depth = ts.bits;
						out.color.primaries = PL_COLOR_PRIM_BT_709;
						out.color.transfer = PL_COLOR_TRC_GAMMA22;

						pl_render_params rparams = pl_render_default_params;
						rparams.dither_params = nullptr;
						rparams.error_diffusion = nullptr;
						rparams.hooks = &stampHook;
						rparams.num_hooks = 1;

						const float clearBlack[3] = { 0.0f, 0.0f, 0.0f };
						pl_frame_clear(gpu, &out, clearBlack);
						Assert::IsTrue(pl_render_image(renderer, &img, &out, &rparams), L"pl_render_image with stamp hook must succeed");
						pl_gpu_finish(gpu);

						std::vector<uint8_t> raw(static_cast<size_t>(w) * h * ts.texelSize, 0);
						pl_tex_transfer_params dl{};
						dl.tex = dstTex;
						dl.ptr = raw.data();
						Assert::IsTrue(pl_tex_download(gpu, &dl), L"pl_tex_download must succeed");

						std::vector<uint32_t> luma(static_cast<size_t>(w) * h, 0);
						for (size_t px = 0; px < luma.size(); ++px)
						{
							if (ts.bits == 8)
								luma[px] = raw[px * 4];
							else if (ts.bits == 10)
							{
								uint32_t packed = 0;
								std::memcpy(&packed, raw.data() + px * 4, sizeof(packed));
								luma[px] = packed & 0x3FFu;
							}
							else
							{
								uint16_t ch = 0;
								std::memcpy(&ch, raw.data() + px * 8, sizeof(ch));
								luma[px] = ch;
							}
						}

						const FS::Result decoded = FS::Decode(luma.data(), w, h, w, ts.bits, Corner::Output, 0.0);
						Assert::IsTrue(decoded.found, L"GPU OUTPUT stamp must decode at zero search offset");
						Assert::AreEqual(word, decoded.word, L"decoded 64-bit stamp word must match exactly");
						Assert::AreEqual(FS::kKindOutput, decoded.kind);
						Assert::AreEqual(27, decoded.aux);
						Assert::AreEqual(uint32_t(0x13579BDFu), decoded.index);

						// Mandatory negative control: invert one data cell (row 1, col 0) -> CRC-16 MUST reject it.
						const double u = FS::UnitOf(h);
						double bx = 0.0, by = 0.0;
						FS::BlockOrigin(w, h, Corner::Output, bx, by);
						const int x0 = FS::PixStart(bx + 1.0 * u);
						const int x1 = FS::PixStart(bx + 2.0 * u);
						const int y0 = FS::PixStart(by + 2.0 * u);
						const int y1 = FS::PixStart(by + 3.0 * u);
						const uint32_t maxCode = (1u << ts.bits) - 1u;
						for (int cy = y0; cy < y1; ++cy)
							for (int cx = x0; cx < x1; ++cx)
								luma[static_cast<size_t>(cy) * w + cx] = maxCode - luma[static_cast<size_t>(cy) * w + cx];
						const FS::Result corrupted = FS::Decode(luma.data(), w, h, w, ts.bits, Corner::Output, 0.0);
						Assert::IsFalse(corrupted.found, L"negative control: flipping 1 rendered data cell must fail CRC-16");

						// TD-29 negative control: same input rendered with num_hooks == 0 must not decode a stamp.
						{
							pl_render_params unhookedParams = rparams;
							unhookedParams.hooks = nullptr;
							unhookedParams.num_hooks = 0;
							pl_frame_clear(gpu, &out, clearBlack);
							Assert::IsTrue(pl_render_image(renderer, &img, &out, &unhookedParams),
								L"negative control: unhooked pl_render_image must succeed");
							pl_gpu_finish(gpu);
							std::vector<uint8_t> unhookedRaw(static_cast<size_t>(w) * h * ts.texelSize, 0);
							pl_tex_transfer_params udl{};
							udl.tex = dstTex;
							udl.ptr = unhookedRaw.data();
							Assert::IsTrue(pl_tex_download(gpu, &udl), L"negative control: unhooked pl_tex_download must succeed");
							std::vector<uint32_t> unhookedLuma(static_cast<size_t>(w) * h, 0);
							for (size_t px = 0; px < unhookedLuma.size(); ++px)
							{
								if (ts.bits == 8)
									unhookedLuma[px] = unhookedRaw[px * 4];
								else if (ts.bits == 10)
								{
									uint32_t packed = 0;
									std::memcpy(&packed, unhookedRaw.data() + px * 4, sizeof(packed));
									unhookedLuma[px] = packed & 0x3FFu;
								}
								else
								{
									uint16_t ch = 0;
									std::memcpy(&ch, unhookedRaw.data() + px * 8, sizeof(ch));
									unhookedLuma[px] = ch;
								}
							}
							Assert::IsFalse(FS::Decode(unhookedLuma.data(), w, h, w, ts.bits, Corner::Output, 0.0).found,
								L"TD-29 negative control: unhooked render (num_hooks == 0) must not decode a stamp");
						}
						++testedConfigs;
					}
				}
			}
			Assert::AreEqual(12, testedConfigs, L"all 3 bit depths x 2 heights x 2 ranges must execute");
		}
	};
}
