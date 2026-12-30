// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V GPU hook tests (moved out of Bill's LibplaceboLutParserTests.cpp; test names unchanged).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysisHost.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/vprenderer/EarlyUploadPolicy.h>
#include <VP-V/tests/SettingsTestSupport.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		// ---- PKG-INA2 helpers (ina2-spec.md s6; the tests are at the end of CaptureUnpackHookTests) ----------------------
		// The assumed commit-A names in one place (see the comment above the INA2 tests).
		using Ina2Range = GpuRgbUnpack::RangeOverride;

		// The spec's codes: black, either side of r210's 64 and 960, mid grey, R10's 940 white, the top code.
		const int kIna2Codes[9] = { 0, 1, 63, 64, 512, 940, 960, 961, 1023 };

		// r210's definition (Blackmagic: 64-960) on 16-bit limited levels 4096-60160, below-black and above-white kept,
		// in floating point: an independent statement of the c9a7 texel (never a tie: the step is 438/7).
		int Ina2R210LimitedTexel(int v)
		{
			return static_cast<int>(std::lround(4096.0 + (v - 64) * (60160.0 - 4096.0) / (960.0 - 64.0)));
		}

		std::wstring Ina2Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		std::string Ina2Name(VideoFrameEncoding e)
		{
			switch (e)
			{
			case VideoFrameEncoding::R210: return "r210";
			case VideoFrameEncoding::R10b: return "R10b";
			case VideoFrameEncoding::R10l: return "R10l";
			case VideoFrameEncoding::R12B: return "R12B";
			case VideoFrameEncoding::R12L: return "R12L";
			case VideoFrameEncoding::ARGB_8BIT: return "ARGB";
			case VideoFrameEncoding::BGRA_8BIT: return "BGRA";
			default: return "other";
			}
		}

		std::vector<uint16_t> Ina2Download(pl_gpu gpu, pl_tex tex)
		{
			Assert::IsNotNull(tex, L"no texture to read back");
			std::vector<uint16_t> samples(static_cast<size_t>(tex->params.w) * tex->params.h * tex->params.format->num_components);
			pl_tex_transfer_params d{};
			d.tex = tex;
			d.ptr = samples.data();
			Assert::IsTrue(pl_tex_download(gpu, &d), L"plane not host-readable");
			return samples;
		}

		// A test frame in the encoding's DeckLink layout (row bytes from VideoState, as the capture gives them).
		struct Ina2Frame
		{
			VideoFrameEncoding encoding = VideoFrameEncoding::R210;
			int width = 0, height = 0;
			size_t rowBytes = 0;
			std::vector<BYTE> bytes;
			std::vector<int> codes;   // AllCodes only: the 10-bit code per pixel and channel (R, G, B)

			int Code(int x, int y, int c) const { return codes[(static_cast<size_t>(y) * width + x) * 3 + c]; }
			// The column of row 1 whose channel c carries kIna2Codes[k] (row 1: R = codes[x % 9], G = codes[(x + 3) % 9],
			// B = codes[(x + 6) % 9]).
			static int TableColumn(int k, int c) { return c == 0 ? k : c == 1 ? (k + 6) % 9 : (k + 3) % 9; }

			static Ina2Frame Make(VideoFrameEncoding e, int w, int h)
			{
				Ina2Frame f;
				f.encoding = e;
				f.width = w;
				f.height = h;
				VideoStateComPtr state = new VideoState();
				state->valid = true;
				state->displayMode = std::make_shared<DisplayMode>(w, h, false, 24000, 1001);
				state->videoFrameEncoding = e;
				state->colorspace = ColorSpace::REC_709;
				f.rowBytes = static_cast<size_t>(state->BytesPerRow());
				f.bytes.assign(static_cast<size_t>(state->BytesPerFrame()), 0);
				return f;
			}

			// Every 10-bit code on every channel (r210 / R10b / R10l). Even rows: R = x, G = 1023 - x, B = 389 x mod 1024
			// (a permutation); odd rows: the spec's nine codes rotated across the channels.
			static Ina2Frame AllCodes(VideoFrameEncoding e)
			{
				Ina2Frame f = Make(e, 1024, 128);
				f.codes.resize(static_cast<size_t>(f.width) * f.height * 3);
				for (int y = 0; y < f.height; ++y)
					for (int x = 0; x < f.width; ++x)
					{
						int v[3];
						if (y % 2 == 0)
						{
							v[0] = x;
							v[1] = 1023 - x;
							v[2] = (x * 389) & 1023;
						}
						else
						{
							v[0] = kIna2Codes[x % 9];
							v[1] = kIna2Codes[(x + 3) % 9];
							v[2] = kIna2Codes[(x + 6) % 9];
						}
						for (int c = 0; c < 3; ++c)
							f.codes[(static_cast<size_t>(y) * f.width + x) * 3 + c] = v[c];
						f.Put(x, y, v[0], v[1], v[2]);
					}
				return f;
			}

			// Random bytes: every byte pattern is a legal code in R12B / R12L / ARGB / BGRA.
			static Ina2Frame Random(VideoFrameEncoding e, uint32_t& seed)
			{
				Ina2Frame f = Make(e, 128, 128);
				for (BYTE& b : f.bytes)
				{
					seed ^= seed << 13;
					seed ^= seed >> 17;
					seed ^= seed << 5;
					b = static_cast<BYTE>(seed);
				}
				return f;
			}

			// One pixel by the format definitions: r210 [00 R10 G10 B10] big-endian; R10b / R10l [R10 G10 B10 00]
			// big / little endian.
			void Put(int x, int y, int r, int g, int b)
			{
				const bool r210 = encoding == VideoFrameEncoding::R210;
				const uint32_t w = r210 ? (uint32_t(r) << 20) | (uint32_t(g) << 10) | uint32_t(b)
					: (uint32_t(r) << 22) | (uint32_t(g) << 12) | (uint32_t(b) << 2);
				BYTE* p = bytes.data() + static_cast<size_t>(y) * rowBytes + 4 * static_cast<size_t>(x);
				const bool big = encoding != VideoFrameEncoding::R10l;
				for (int k = 0; k < 4; ++k)
					p[k] = static_cast<BYTE>(w >> (big ? 24 - 8 * k : 8 * k));
			}
		};

		// Sets / clears one environment variable in both copies (Win32 block and CRT) and restores it afterwards.
		class Ina2EnvGuard
		{
		public:
			explicit Ina2EnvGuard(const char* variable) : name(variable)
			{
				char value[256] = {};
				const DWORD n = GetEnvironmentVariableA(name, value, sizeof(value));
				had = n > 0 && n < sizeof(value);
				if (had) saved = value;
			}
			~Ina2EnvGuard() { Set(had ? saved.c_str() : nullptr); }
			Ina2EnvGuard(const Ina2EnvGuard&) = delete;
			Ina2EnvGuard& operator=(const Ina2EnvGuard&) = delete;
			void Set(const char* value) const
			{
				SetEnvironmentVariableA(name, value);
				_putenv_s(name, value ? value : "");
			}

		private:
			const char* name;
			bool had = false;
			std::string saved;
		};

		struct PlTexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			~PlTexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			PlTexGuard(const PlTexGuard&) = delete;
			PlTexGuard& operator=(const PlTexGuard&) = delete;
			PlTexGuard(pl_gpu g = nullptr, pl_tex t = nullptr) : gpu(g), tex(t) {}
		};

		struct PlTexPairGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex[2] = { nullptr, nullptr };
			~PlTexPairGuard()
			{
				if (gpu)
				{
					pl_tex_destroy(gpu, &tex[0]);
					pl_tex_destroy(gpu, &tex[1]);
				}
			}
			PlTexPairGuard(const PlTexPairGuard&) = delete;
			PlTexPairGuard& operator=(const PlTexPairGuard&) = delete;
			explicit PlTexPairGuard(pl_gpu g = nullptr) : gpu(g) {}
		};

		struct PlBufGuard
		{
			pl_gpu gpu = nullptr;
			pl_buf buf = nullptr;
			~PlBufGuard() { if (gpu && buf) pl_buf_destroy(gpu, &buf); }
			PlBufGuard(const PlBufGuard&) = delete;
			PlBufGuard& operator=(const PlBufGuard&) = delete;
			PlBufGuard(pl_gpu g = nullptr, pl_buf b = nullptr) : gpu(g), buf(b) {}
		};

		struct EarlyUploadGuard
		{
			EarlyUpload* early = nullptr;
			~EarlyUploadGuard() { if (early) early->Close(); }
			EarlyUploadGuard(const EarlyUploadGuard&) = delete;
			EarlyUploadGuard& operator=(const EarlyUploadGuard&) = delete;
			explicit EarlyUploadGuard(EarlyUpload* e) : early(e) {}
		};

		template <typename UnpackT>
		struct PlTimerBindGuard
		{
			pl_gpu gpu = nullptr;
			UnpackT* unpack = nullptr;
			pl_timer timer = nullptr;
			~PlTimerBindGuard()
			{
				if (unpack) unpack->SetTimerForTest(nullptr);
				if (gpu && timer) pl_timer_destroy(gpu, &timer);
			}
			PlTimerBindGuard(const PlTimerBindGuard&) = delete;
			PlTimerBindGuard& operator=(const PlTimerBindGuard&) = delete;
			PlTimerBindGuard(pl_gpu g, UnpackT* u, pl_timer t) : gpu(g), unpack(u), timer(t) {}
		};
	}

	TEST_CLASS(CaptureUnpackHookTests)
	{
	public:


		TEST_METHOD(EarlyUploadMatchesTheRenderUploadAndNeverReusesBusySlots)
		{
			// Option A of the pinned-memory work (owner 2026-10-15): a frame
			// uploaded early on a second device (EarlyUpload) unpacks to exactly
			// the planes of today's upload (V210 and R12B); a held slot is never
			// handed out again; a slot comes back once its handle is gone and its
			// GPU uses are released; the byte cap is honoured.
			std::string log;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			fixture.CaptureLog(&log);
			EarlyUpload early;
			EarlyUploadGuard earlyGuard(&early);
			Assert::IsTrue(early.Open(fixture.Device(), gpu, 2),
				ExtendedRangeGpuProbe::ToWide("EarlyUpload::Open failed: " + early.LastError()).c_str());
			uint32_t seed = 0xabcdef1u;
			auto next = [&seed]() { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
			auto download = [&](pl_tex tex)
			{
				std::vector<uint16_t> samples(static_cast<size_t>(tex->params.w) * tex->params.h * tex->params.format->num_components);
				pl_tex_transfer_params d{};
				d.tex = tex;
				d.ptr = samples.data();
				Assert::IsTrue(pl_tex_download(gpu, &d), L"plane not host-readable");
				return samples;
			};
			// V210: the early-uploaded frame against today's pointer upload.
			{
				GpuCaptureUnpack unpack(fixture.Log(), gpu);
				unpack.SetHostReadableForTest(true);
				const int width = 1920, height = 100;
				const size_t rowBytes = static_cast<size_t>((width + 47) / 48) * 128;
				std::vector<uint8_t> frame(rowBytes * height);
				for (uint8_t& b : frame) b = static_cast<uint8_t>(next());
				PlTexPairGuard normal(gpu), viaEarly(gpu);
				Assert::IsTrue(unpack.Unpack(VideoFrameEncoding::V210, frame.data(), rowBytes, width, height, normal.tex));
				const std::vector<uint16_t> wantY = download(normal.tex[0]), wantUV = download(normal.tex[1]);
				EarlyUpload::SlotHandle slot = early.Upload(frame.data(), rowBytes, height);
				Assert::IsTrue(slot != nullptr, L"V210: a free slot");
				pl_tex uploaded = early.Acquire(*slot);
				Assert::IsNotNull(uploaded, ExtendedRangeGpuProbe::ToWide(early.LastError()).c_str());
				Assert::IsTrue(unpack.Unpack(VideoFrameEncoding::V210, nullptr, rowBytes, width, height, viaEarly.tex, uploaded),
					ExtendedRangeGpuProbe::ToWide(unpack.Error()).c_str());
				early.Used(*slot);
				const bool v210NonZero = std::any_of(wantY.begin(), wantY.end(), [](uint16_t s) { return s != 0; })
					&& std::any_of(wantUV.begin(), wantUV.end(), [](uint16_t s) { return s != 0; });
				Assert::IsTrue(v210NonZero, L"V210: reference planes must contain non-zero decoded samples");
				Assert::IsTrue(download(viaEarly.tex[0]) == wantY && download(viaEarly.tex[1]) == wantUV, L"V210: early upload differs");
			}
			// R12B through GpuRgbUnpack, and the slot rules.
			{
				GpuRgbUnpack unpack(fixture.Log(), gpu);
				unpack.SetHostReadableForTest(true);
				const int width = 1920, height = 100;
				const size_t rowBytes = static_cast<size_t>(width) * 36 / 8;
				std::vector<uint8_t> frames[3];
				for (auto& f : frames) { f.resize(rowBytes * height); for (uint8_t& b : f) b = static_cast<uint8_t>(next()); }
				auto expected = [&](const std::vector<uint8_t>& f)
				{
					PlTexGuard rgb(gpu), luma(gpu);
					Assert::IsTrue(unpack.Unpack(VideoFrameEncoding::R12B, false, f.data(), rowBytes, width, height, rgb.tex, luma.tex));
					return std::pair<std::vector<uint16_t>, std::vector<uint16_t>>(download(rgb.tex), download(luma.tex));
				};
				auto viaEarly = [&](EarlyUpload::SlotHandle& s)
				{
					PlTexGuard rgb(gpu), luma(gpu);
					pl_tex uploaded = early.Acquire(*s);
					Assert::IsNotNull(uploaded);
					Assert::IsTrue(unpack.Unpack(VideoFrameEncoding::R12B, false, nullptr, rowBytes, width, height, rgb.tex, luma.tex, false, uploaded));
					early.Used(*s);
					return std::pair<std::vector<uint16_t>, std::vector<uint16_t>>(download(rgb.tex), download(luma.tex));
				};
				const auto exp0 = expected(frames[0]);
				const auto exp1 = expected(frames[1]);
				const auto exp2 = expected(frames[2]);
				auto hasNonZero = [](const std::pair<std::vector<uint16_t>, std::vector<uint16_t>>& p)
				{
					return std::any_of(p.first.begin(), p.first.end(), [](uint16_t s) { return s != 0; })
						&& std::any_of(p.second.begin(), p.second.end(), [](uint16_t s) { return s != 0; });
				};
				Assert::IsTrue(hasNonZero(exp0) && hasNonZero(exp1) && hasNonZero(exp2),
					L"R12B: reference RGB and luma planes must contain non-zero samples");
				Assert::IsTrue(exp0 != exp1 && exp1 != exp2 && exp0 != exp2,
					L"R12B: negative control requires three distinct frame payloads so slot-aliasing bugs cannot pass vacuously");
				EarlyUpload::SlotHandle a = early.Upload(frames[0].data(), rowBytes, height);
				EarlyUpload::SlotHandle b = early.Upload(frames[1].data(), rowBytes, height);
				Assert::IsTrue(a && b, L"two slots");
				Assert::IsTrue(early.Upload(frames[2].data(), rowBytes, height) == nullptr, L"both slots held: none handed out");
				Assert::IsTrue(viaEarly(a) == exp0, L"R12B slot A differs");
				Assert::IsTrue(viaEarly(b) == exp1, L"R12B slot B differs");
				a.reset();   // its payload gone; its GPU use released once the GPU passes it
				pl_gpu_finish(gpu);
				EarlyUpload::SlotHandle c = early.Upload(frames[2].data(), rowBytes, height);
				Assert::IsTrue(c != nullptr, L"a released slot comes back");
				Assert::IsTrue(viaEarly(c) == exp2, L"R12B reused slot differs");
				Assert::IsTrue(viaEarly(b) == exp1, L"R12B slot B still intact after the reuse");
			}
			const EarlyUpload::Stats stats = early.GetStats();
			Assert::IsTrue(stats.noFreeSlot >= 1 && stats.failures == 0, L"stats");
			early.Close();
			// The cap: a pool too small for one frame hands nothing out.
			EarlyUpload tiny;
			EarlyUploadGuard tinyGuard(&tiny);
			Assert::IsTrue(tiny.Open(fixture.Device(), gpu, 2, 1024));
			std::vector<uint8_t> f(1920 * 4 * 100);
			Assert::IsTrue(tiny.Upload(f.data(), 1920 * 4, 100) == nullptr, L"over the cap: nothing");
			tiny.Close();
			AssertCleanLibplaceboLog(log);
			Logger::WriteMessage(("EarlyUpload: " + std::to_string(stats.uploads) + " uploads, " +
				std::to_string(stats.noFreeSlot) + " with no free slot, " + std::to_string(stats.slotsMade) + " textures\n").c_str());
		}

		// IN-17: compact GpuWarp correctness check for pointer & host-mapped upload (bit-exact round-trip,
		// non-blocking pl_buf_poll idle after pl_gpu_finish, and 1-byte mutation negative control). No timing here: the
		// 4K timing loop is CaptureUnpackBenchTests::PinnedUpload4KTimingBench in this file (Category Bench).
		// LS-IN-CAP L11a: renamed from the stale PinnedUploadCapabilitiesAndTiming (it measures no timing).
		TEST_METHOD(PinnedUploadRoundTripsBitExactAndMappedBuffersIdle)
		{
			std::string log;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			fixture.CaptureLog(&log);
			const pl_gpu_limits& lim = gpu->limits;
			const int width = 256, height = 64;
			const size_t rowBytes = static_cast<size_t>(width) * 4u;
			const size_t bytes = rowBytes * height;
			std::vector<uint8_t> frame(bytes);
			uint32_t seed = 0x12345u;
			for (uint8_t& b : frame) { seed = seed * 1664525u + 1013904223u; b = static_cast<uint8_t>(seed >> 24); }
			pl_fmt rgba8 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rgba8);
			pl_tex_params tp{};
			tp.w = width;
			tp.h = height;
			tp.format = rgba8;
			tp.sampleable = true;
			tp.host_writable = true;
			tp.host_readable = true;
			PlTexGuard texGuard(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(texGuard.tex);
			auto download = [&]()
			{
				std::vector<uint8_t> back(bytes, 0);
				pl_tex_transfer_params d{};
				d.tex = texGuard.tex;
				d.ptr = back.data();
				d.row_pitch = rowBytes;
				Assert::IsTrue(pl_tex_download(gpu, &d), L"download failed");
				return back;
			};

			// Pointer upload round-trip bit-exact.
			{
				pl_tex_transfer_params u{};
				u.tex = texGuard.tex;
				u.ptr = frame.data();
				u.row_pitch = rowBytes;
				Assert::IsTrue(pl_tex_upload(gpu, &u), L"pointer upload");
				pl_gpu_finish(gpu);
				Assert::IsTrue(download() == frame, L"pointer upload bit-exact match");
			}

			int mappedTested = 0;
			for (const enum pl_buf_mem_type mem : { PL_BUF_MEM_HOST, PL_BUF_MEM_DEVICE })
			{
				pl_buf_params bp{};
				bp.size = bytes;
				bp.host_mapped = true;
				bp.memory_type = mem;
				PlBufGuard bufGuard(gpu, (lim.max_mapped_size >= bytes && (mem == PL_BUF_MEM_HOST || lim.max_mapped_vram >= bytes)) ?
					pl_buf_create(gpu, &bp) : nullptr);
				if (!bufGuard.buf || !bufGuard.buf->data)
					continue;
				++mappedTested;
				std::memcpy(bufGuard.buf->data, frame.data(), bytes);
				pl_tex_transfer_params u{};
				u.tex = texGuard.tex;
				u.buf = bufGuard.buf;
				u.row_pitch = rowBytes;
				Assert::IsTrue(pl_tex_upload(gpu, &u), L"mapped upload");
				pl_gpu_finish(gpu);
				Assert::IsTrue(download() == frame, L"mapped upload bit-exact match");
				Assert::IsFalse(pl_buf_poll(gpu, bufGuard.buf, 0), L"mapped upload buffer must be idle after pl_gpu_finish");

				// Same-input negative control (Rule 3): mutating 1 byte in the upload buffer must diverge on readback.
				static_cast<uint8_t*>(bufGuard.buf->data)[bytes / 2] ^= 0xFFu;
				Assert::IsTrue(pl_tex_upload(gpu, &u), L"mutated upload");
				pl_gpu_finish(gpu);
				Assert::IsTrue(download() != frame, L"negative control: 1-byte mutation must diverge from original frame");
			}
			if (lim.max_mapped_size >= bytes)
				Assert::IsTrue(mappedTested > 0, L"device reports host-mapped support >= raster size; at least one mapped upload must run");
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(GpuRgbUnpackMatchesTheCpuDecode)
		{
			// Roadmap item 2 (owner 2026-10-15): native ingest of R12B, R12L and
			// r210. With random bytes (row padding included): the luma equals the
			// CPU formatter's P010 Y plane sample for sample (BT.709 and BT.2020;
			// the matcher sees what it saw on the converted path), and the RGB
			// texture holds each pixel decoded independently here (R12: the
			// 12-bit value << 4; r210: 64-960 mapped to 16-bit limited levels,
			// below-black and above-white kept). Widths at several packings;
			// geometry the pass cannot take (an R12 width not a multiple of 8)
			// is refused, so the renderer keeps the CPU conversion.
			std::string log;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			fixture.CaptureLog(&log);
			GpuRgbUnpack unpack(fixture.Log(), gpu);
			unpack.SetHostReadableForTest(true);
			PlTexGuard rgb(gpu), luma(gpu);
			uint32_t seed = 0x9e3779b9u;
			auto next = [&seed]() { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
			auto download = [&](pl_tex tex)
			{
				std::vector<uint16_t> samples(static_cast<size_t>(tex->params.w) * tex->params.h *
					tex->params.format->num_components);
				pl_tex_transfer_params d{};
				d.tex = tex;
				d.ptr = samples.data();
				Assert::IsTrue(pl_tex_download(gpu, &d), L"plane not host-readable");
				return samples;
			};
			// An independent decode of pixel x of a row (SMPTE 268M C4 for R12;
			// big-endian [00 R G B] for r210).
			auto decode = [](VideoFrameEncoding encoding, const BYTE* row, int x, int rgbOut[3])
			{
				if (encoding == VideoFrameEncoding::R210)
				{
					const uint32_t w = (uint32_t(row[4 * x]) << 24) | (uint32_t(row[4 * x + 1]) << 16) |
						(uint32_t(row[4 * x + 2]) << 8) | row[4 * x + 3];
					rgbOut[0] = int((w >> 20) & 1023u);
					rgbOut[1] = int((w >> 10) & 1023u);
					rgbOut[2] = int(w & 1023u);
					return;
				}
				if (encoding == VideoFrameEncoding::ARGB_8BIT || encoding == VideoFrameEncoding::BGRA_8BIT)
				{
					const BYTE* q = row + 4 * x;
					const bool argb = encoding == VideoFrameEncoding::ARGB_8BIT;
					rgbOut[0] = argb ? q[1] : q[2];
					rgbOut[1] = q[argb ? 2 : 1];
					rgbOut[2] = argb ? q[3] : q[0];
					return;
				}
				if (encoding == VideoFrameEncoding::R10b || encoding == VideoFrameEncoding::R10l)
				{
					const BYTE* q = row + 4 * x;
					const uint32_t w = encoding == VideoFrameEncoding::R10b ?
						(uint32_t(q[0]) << 24) | (uint32_t(q[1]) << 16) | (uint32_t(q[2]) << 8) | q[3] :
						(uint32_t(q[3]) << 24) | (uint32_t(q[2]) << 16) | (uint32_t(q[1]) << 8) | q[0];
					rgbOut[0] = int((w >> 22) & 1023u);
					rgbOut[1] = int((w >> 12) & 1023u);
					rgbOut[2] = int((w >> 2) & 1023u);
					return;
				}
				// The pair's nine bytes in stream order; R12B reverses every
				// 32-bit word of its 36-byte block (stream byte k of the block
				// is at k ^ 3).
				const int pair = x / 2;
				BYTE b[9];
				for (int k = 0; k < 9; ++k)
				{
					const int stream = pair * 9 + k;
					b[k] = encoding == VideoFrameEncoding::R12B ? row[(stream / 36) * 36 + ((stream % 36) ^ 3)] : row[stream];
				}
				const int v[6] = { b[0] | ((b[1] & 15) << 8), (b[1] >> 4) | (b[2] << 4), b[3] | ((b[4] & 15) << 8),
					(b[4] >> 4) | (b[5] << 4), b[6] | ((b[7] & 15) << 8), (b[7] >> 4) | (b[8] << 4) };
				for (int c = 0; c < 3; ++c)
					rgbOut[c] = v[(x & 1) * 3 + c];
			};
			int cases = 0;
			for (const VideoFrameEncoding encoding : { VideoFrameEncoding::R12B, VideoFrameEncoding::R12L, VideoFrameEncoding::R210,
				VideoFrameEncoding::R10b, VideoFrameEncoding::R10l, VideoFrameEncoding::ARGB_8BIT, VideoFrameEncoding::BGRA_8BIT })
				for (const ColorSpace space : { ColorSpace::REC_709, ColorSpace::BT_2020 })
					for (const int width : encoding == VideoFrameEncoding::R12B || encoding == VideoFrameEncoding::R12L ?
						std::vector<int>{ 104, 136, 1920 } : std::vector<int>{ 120, 122, 130, 1920 })
					{
						const int height = 100;
						VideoStateComPtr state = new VideoState();
						state->valid = true;
						state->displayMode = std::make_shared<DisplayMode>(width, height, false, 24000, 1001);
						state->videoFrameEncoding = encoding;
						state->colorspace = space;
						const size_t rowBytes = static_cast<size_t>(state->BytesPerRow());
						std::vector<BYTE> source(static_cast<size_t>(state->BytesPerFrame()));
						for (BYTE& b : source) b = static_cast<BYTE>(next());
						std::unique_ptr<IVideoFrameFormatter> cpu;
						if (GpuRgbUnpack::Is8Bit(encoding)) cpu = std::make_unique<CARGBtoP010VideoFrameFormatter>();
						else cpu = std::make_unique<CDeckLinkRGBToP010VideoFrameFormatter>();
						cpu->OnVideoState(state);
						std::vector<BYTE> expected(static_cast<size_t>(cpu->GetOutFrameSize()));
						const VideoFrame frame(source.data(), 1, 0, nullptr);
						Assert::IsTrue(cpu->FormatVideoFrame(frame, expected.data()), L"CPU conversion failed");
						const std::wstring name = std::wstring(encoding == VideoFrameEncoding::R12B ? L"R12B " :
							encoding == VideoFrameEncoding::R12L ? L"R12L " : encoding == VideoFrameEncoding::R210 ? L"r210 " :
							encoding == VideoFrameEncoding::R10b ? L"R10b " : encoding == VideoFrameEncoding::R10l ? L"R10l " :
							encoding == VideoFrameEncoding::ARGB_8BIT ? L"ARGB " : L"BGRA ") +
							(space == ColorSpace::BT_2020 ? L"2020 " : L"709 ") + std::to_wstring(width);
						Assert::IsTrue(unpack.Unpack(encoding, space == ColorSpace::BT_2020, source.data(), rowBytes, width, height, rgb.tex, luma.tex),
							(name + L": " + ExtendedRangeGpuProbe::ToWide(unpack.Error())).c_str());
						const std::vector<uint16_t> gotLuma = download(luma.tex), gotRgb = download(rgb.tex);
						// The luma-only mode (the de-judder's next / ahead frames): the
						// same luma, the picture untouched.
						{
							PlTexGuard lumaOnly(gpu), untouched(gpu);
							Assert::IsTrue(unpack.Unpack(encoding, space == ColorSpace::BT_2020, source.data(), rowBytes, width, height,
								untouched.tex, lumaOnly.tex, true), (name + L": luma-only unpack").c_str());
							Assert::IsTrue(untouched.tex == nullptr, (name + L": luma-only made no picture").c_str());
							Assert::IsTrue(download(lumaOnly.tex) == gotLuma, (name + L": luma-only luma differs").c_str());
						}
						const uint16_t* wantLuma = reinterpret_cast<const uint16_t*>(expected.data());
						for (int y = 0; y < height; ++y)
							for (int x = 0; x < width; ++x)
							{
								const size_t i = static_cast<size_t>(y) * width + x;
								if (gotLuma[i] != wantLuma[i])
									Assert::Fail((name + L": luma differs from the CPU formatter at (" + std::to_wstring(x) + L", " +
										std::to_wstring(y) + L"): " + std::to_wstring(gotLuma[i]) + L" vs " + std::to_wstring(wantLuma[i])).c_str());
								int v[3];
								decode(encoding, source.data() + static_cast<size_t>(y) * rowBytes, x, v);
								for (int c = 0; c < 3; ++c)
								{
									const int want = encoding == VideoFrameEncoding::R210 ?
										(4096 * 7 + (v[c] - 64) * 438 + 3) / 7 :
										encoding == VideoFrameEncoding::R10b || encoding == VideoFrameEncoding::R10l ? v[c] << 6 :
										GpuRgbUnpack::Is8Bit(encoding) ? v[c] << 8 : v[c] << 4;
									if (gotRgb[i * 4 + c] != want)
										Assert::Fail((name + L": RGB differs at (" + std::to_wstring(x) + L", " + std::to_wstring(y) +
											L") component " + std::to_wstring(c) + L": " + std::to_wstring(gotRgb[i * 4 + c]) + L" vs " +
											std::to_wstring(want)).c_str());
								}
							}
						++cases;
					}
			// Refused geometry: the renderer keeps the CPU conversion.
			std::vector<BYTE> narrow(1366 * 36 / 8 * 4 + 64);
			Assert::IsFalse(unpack.Unpack(VideoFrameEncoding::R12L, false, narrow.data(), 6148, 1366, 4, rgb.tex, luma.tex),
				L"an R12 width not a multiple of 8 must be refused");
			Assert::IsFalse(GpuRgbUnpack::Supports(VideoFrameEncoding::V210) || GpuRgbUnpack::Supports(VideoFrameEncoding::UYVY),
				L"only the RGB formats take this pass");
			AssertCleanLibplaceboLog(log);
			Logger::WriteMessage(("GpuRgbUnpack: " + std::to_string(cases) + " cases matched the CPU decode\n").c_str());
		}

		TEST_METHOD(GpuCaptureUnpackMatchesTheCpuFormatters)
		{
			// capture_path: gpu (owner 2026-10-13): the GPU unpack of raw
			// DeckLink V210 / UYVY / HDYC equals the CPU formatters' P210 sample
			// for sample, at every V210 packing phase (widths 96, 98, 100 end a
			// line on pack phase 0, 2, 4: widths 120, 122, 124) and at 1920, with random bytes
			// (padding included). Then the GPU pass and the CPU conversion it
			// replaces are timed at 3840x2160 (report).
			std::string log;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			fixture.CaptureLog(&log);
			GpuCaptureUnpack unpack(fixture.Log(), gpu);
			unpack.SetHostReadableForTest(true);
			PlTexPairGuard planes(gpu);
			uint32_t seed = 0x2545f491u;
			auto next = [&seed]() { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
			auto makeState = [](VideoFrameEncoding encoding, int width, int height)
			{
				VideoStateComPtr state = new VideoState();
				state->valid = true;
				state->displayMode = std::make_shared<DisplayMode>(width, height, false, 60000, 1001);
				state->videoFrameEncoding = encoding;
				state->colorspace = ColorSpace::REC_709;
				return state;
			};
			auto download = [&](pl_tex tex)
			{
				std::vector<uint16_t> samples(static_cast<size_t>(tex->params.w) * tex->params.h *
					tex->params.format->num_components);
				pl_tex_transfer_params d{};
				d.tex = tex;
				d.ptr = samples.data();
				Assert::IsTrue(pl_tex_download(gpu, &d), L"plane not host-readable");
				return samples;
			};
			for (const VideoFrameEncoding encoding : { VideoFrameEncoding::V210, VideoFrameEncoding::UYVY, VideoFrameEncoding::HDYC })
				for (const int width : { 120, 122, 124, 1920 })
				{
					const int height = 100;
					VideoStateComPtr state = makeState(encoding, width, height);
					const size_t rowBytes = static_cast<size_t>(state->BytesPerRow());
					std::vector<BYTE> source(static_cast<size_t>(state->BytesPerFrame()));
					for (BYTE& b : source) b = static_cast<BYTE>(next());
					std::unique_ptr<IVideoFrameFormatter> cpu;
					if (encoding == VideoFrameEncoding::V210) cpu = std::make_unique<CV210toP210VideoFrameFormatter>();
					else cpu = std::make_unique<CUYVYtoP210VideoFrameFormatter>();
					cpu->OnVideoState(state);
					std::vector<BYTE> expected(static_cast<size_t>(cpu->GetOutFrameSize()));
					const VideoFrame frame(source.data(), 1, 0, nullptr);
					Assert::IsTrue(cpu->FormatVideoFrame(frame, expected.data()));
					const std::wstring name = (encoding == VideoFrameEncoding::V210 ? L"V210 " :
						encoding == VideoFrameEncoding::UYVY ? L"UYVY " : L"HDYC ") + std::to_wstring(width);
					Assert::IsTrue(unpack.Unpack(encoding, source.data(), rowBytes, width, height, planes.tex),
						(name + L": " + std::wstring(unpack.Error().begin(), unpack.Error().end()) + L"; log: " +
							std::wstring(log.begin(), log.end())).c_str());
					const auto contract = cpu->GetOutputContract(), gpuContract = GpuCaptureUnpack::Contract(encoding);
					Assert::IsTrue(contract.sampleRange == gpuContract.sampleRange && contract.colorDepth == gpuContract.colorDepth &&
						contract.bitShift == gpuContract.bitShift, (name + L": the contract").c_str());
					const std::vector<uint16_t> y = download(planes.tex[0]), uv = download(planes.tex[1]);
					const uint16_t* cpuY = reinterpret_cast<const uint16_t*>(expected.data());
					const uint16_t* cpuUv = cpuY + static_cast<size_t>(width) * height;
					size_t yDiff = 0, uvDiff = 0, first = SIZE_MAX;
					for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i)
						if (y[i] != cpuY[i]) { ++yDiff; first = std::min(first, i); }
					for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i)
						if (uv[i] != cpuUv[i]) { ++uvDiff; first = std::min(first, i); }
					Assert::IsTrue(yDiff == 0 && uvDiff == 0, (name + L": " + std::to_wstring(yDiff) + L" luma and " +
						std::to_wstring(uvDiff) + L" chroma samples differ (first at " + std::to_wstring(first) + L")").c_str());
				}
			AssertCleanLibplaceboLog(log);
		}

		// LS-IN-CAP item 2 (IN-A-06). Contract (ls-in-cap-spec.md 2): GpuCaptureUnpack reads VP_TEST_CAPTURE_UNPACK_FAIL ONCE,
		// in its constructor (as GpuDolbyVisionTunnelUnpack does for VP_TEST_DV_UNPACK_FAIL), and
		// GpuCaptureUnpack::ForceFailEnvReads() counts those reads process-wide.
		//   - set AFTER construction: no effect (the base reads it inside every Unpack, so `clean` fails there);
		//   - set BEFORE construction: Unpack fails with the base's error text, "forced by VP_TEST_CAPTURE_UNPACK_FAIL";
		//   - kCalls Unpack calls on two live objects add 0 reads (the base: one _dupenv_s per call, 2 * kCalls).
		// Negative control: constructing an object adds exactly one read (the counter counts real reads, it is not stuck
		// at 0), and only the value 1 forces the failure. RED on the base: ForceFailEnvReads does not exist; behaviourally
		// the `clean` unpacks fail once the variable is set.
		TEST_METHOD(GpuCaptureUnpackFailHookIsReadOnceAtConstruction)
		{
			std::string log;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			fixture.CaptureLog(&log);
			const Ina2EnvGuard guard("VP_TEST_CAPTURE_UNPACK_FAIL");
			const int width = 64, height = 8;
			const size_t rowBytes = static_cast<size_t>(width) * 2;   // UYVY: two bytes per pixel
			std::vector<uint8_t> frame(rowBytes * height);
			uint32_t seed = 0x6a09e667u;
			for (uint8_t& b : frame) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; b = static_cast<uint8_t>(seed); }
			PlTexPairGuard planes(gpu);
			auto unpackWith = [&](GpuCaptureUnpack& u) {
				return u.Unpack(VideoFrameEncoding::UYVY, frame.data(), rowBytes, width, height, planes.tex); };
			const std::string forcedText = "forced by VP_TEST_CAPTURE_UNPACK_FAIL";

			guard.Set(nullptr);
			GpuCaptureUnpack clean(fixture.Log(), gpu);
			guard.Set("1");
			GpuCaptureUnpack forced(fixture.Log(), gpu);
			const uint64_t readsBefore = GpuCaptureUnpack::ForceFailEnvReads();
			constexpr int kCalls = 6;
			for (int call = 0; call < kCalls; ++call)
			{
				Assert::IsTrue(unpackWith(clean), Ina2Wide("set after construction: no effect, the unpack runs: " + clean.Error()).c_str());
				Assert::IsFalse(unpackWith(forced), L"set before construction: the unpack fails");
				Assert::AreEqual(forcedText, forced.Error(), L"the forced failure keeps its error text");
			}
			const uint64_t perCallReads = GpuCaptureUnpack::ForceFailEnvReads() - readsBefore;
			Assert::AreEqual<uint64_t>(0, perCallReads,
				(L"no environment read per Unpack call (" + std::to_wstring(2 * kCalls) + L" calls, the base reads once per call)").c_str());
			guard.Set(nullptr);
			Assert::IsFalse(unpackWith(forced), L"read once: clearing the variable later does not heal the forced object");
			Assert::IsTrue(unpackWith(clean), Ina2Wide("cleared: the clean object still unpacks: " + clean.Error()).c_str());

			// Negative control: a construction is one read; only the value 1 forces the failure.
			guard.Set("0");
			const uint64_t beforeConstruction = GpuCaptureUnpack::ForceFailEnvReads();
			GpuCaptureUnpack zero(fixture.Log(), gpu);
			Assert::AreEqual<uint64_t>(1, GpuCaptureUnpack::ForceFailEnvReads() - beforeConstruction,
				L"negative control: constructing an object reads the variable exactly once");
			Assert::IsTrue(unpackWith(zero), Ina2Wide("only the value 1 forces the failure: " + zero.Error()).c_str());
			AssertCleanLibplaceboLog(log);
		}
	};

	// IN-17 + IN-19: opt-in Bench-only 4K pinned upload and capture/RGB unpack timing benchmarks.
	TEST_CLASS(CaptureUnpackBenchTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(PinnedUpload4KTimingBench)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PinnedUpload4KTimingBench)
		{
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Bench,
				"PinnedUpload4KTimingBench",
				HardwarePrerequisites::BenchOptedIn(),
				"set VP_TEST_BENCH=1 to run the 4K pinned-upload timing benchmark"))
				return;
			std::string hwReason;
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"PinnedUpload4KTimingBench",
				HardwarePrerequisites::HardwareD3D11Renderer(hwReason),
				hwReason))
				return;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const pl_gpu_limits& lim = gpu->limits;
			const int width = 3840, height = 2160;
			const size_t rowBytes = static_cast<size_t>(width) * 36 / 8;
			const size_t bytes = rowBytes * height;
			std::vector<uint8_t> frame(bytes);
			uint32_t seed = 0x12345u;
			for (uint8_t& b : frame) { seed = seed * 1664525u + 1013904223u; b = static_cast<uint8_t>(seed >> 24); }
			pl_fmt rgba8 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rgba8);
			pl_tex_params tp{};
			tp.w = static_cast<int>(rowBytes / 4);
			tp.h = height;
			tp.format = rgba8;
			tp.sampleable = true;
			tp.host_writable = true;
			tp.host_readable = true;
			PlTexGuard texGuard(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(texGuard.tex);
			auto ms = [](std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b)
			{ return std::chrono::duration<double, std::milli>(b - a).count(); };
			double pointerMs = 1e30;
			for (int run = 0; run < 6; ++run)
			{
				pl_gpu_finish(gpu);
				const auto t0 = std::chrono::steady_clock::now();
				pl_tex_transfer_params u{};
				u.tex = texGuard.tex;
				u.ptr = frame.data();
				u.row_pitch = rowBytes;
				Assert::IsTrue(pl_tex_upload(gpu, &u));
				pl_gpu_finish(gpu);
				pointerMs = std::min(pointerMs, ms(t0, std::chrono::steady_clock::now()));
			}
			int mappedTested = 0;
			for (const enum pl_buf_mem_type mem : { PL_BUF_MEM_HOST, PL_BUF_MEM_DEVICE })
			{
				pl_buf_params bp{};
				bp.size = bytes;
				bp.host_mapped = true;
				bp.memory_type = mem;
				PlBufGuard bufGuard(gpu, (lim.max_mapped_size >= bytes && (mem == PL_BUF_MEM_HOST || lim.max_mapped_vram >= bytes)) ?
					pl_buf_create(gpu, &bp) : nullptr);
				if (!bufGuard.buf || !bufGuard.buf->data)
					continue;
				++mappedTested;
				double copyMs = 1e30, uploadMs = 1e30;
				for (int run = 0; run < 6; ++run)
				{
					pl_gpu_finish(gpu);
					const auto t0 = std::chrono::steady_clock::now();
					std::memcpy(bufGuard.buf->data, frame.data(), bytes);
					const auto t1 = std::chrono::steady_clock::now();
					pl_tex_transfer_params u{};
					u.tex = texGuard.tex;
					u.buf = bufGuard.buf;
				u.row_pitch = rowBytes;
					Assert::IsTrue(pl_tex_upload(gpu, &u));
					pl_gpu_finish(gpu);
					const auto t2 = std::chrono::steady_clock::now();
					copyMs = std::min(copyMs, ms(t0, t1));
					uploadMs = std::min(uploadMs, ms(t1, t2));
				}
				char line[320];
				std::snprintf(line, sizeof(line), "Pinned upload 4K R12B (%zu MB): %s copy %.2f ms + upload %.2f ms (pointer %.2f ms)\n",
					bytes >> 20, mem == PL_BUF_MEM_HOST ? "host" : "vram", copyMs, uploadMs, pointerMs);
				Logger::WriteMessage(line);
			}
			Assert::IsTrue(mappedTested > 0, L"hardware GPU benchmark must exercise at least one 4K host-mapped upload buffer");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuRgbAndCaptureUnpack4KTimingBench)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuRgbAndCaptureUnpack4KTimingBench)
		{
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Bench,
				"GpuRgbAndCaptureUnpack4KTimingBench",
				HardwarePrerequisites::BenchOptedIn(),
				"set VP_TEST_BENCH=1 to run the 4K GPU unpack timing benchmark"))
				return;
			std::string hwReason;
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"GpuRgbAndCaptureUnpack4KTimingBench",
				HardwarePrerequisites::HardwareD3D11Renderer(hwReason),
				hwReason))
				return;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			uint32_t seed = 0x9e3779b9u;
			auto next = [&seed]() { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };

			// 4K RGB unpack timing (R12B, R210, ARGB_8BIT).
			{
				GpuRgbUnpack unpack(fixture.Log(), gpu);
				PlTexGuard rgb(gpu), luma(gpu);
				for (const VideoFrameEncoding encoding : { VideoFrameEncoding::R12B, VideoFrameEncoding::R210, VideoFrameEncoding::ARGB_8BIT })
				{
					const int width = 3840, height = 2160;
					VideoStateComPtr state = new VideoState();
					state->valid = true;
					state->displayMode = std::make_shared<DisplayMode>(width, height, false, 24000, 1001);
					state->videoFrameEncoding = encoding;
					state->colorspace = ColorSpace::REC_709;
					std::vector<BYTE> source(static_cast<size_t>(state->BytesPerFrame()));
					for (BYTE& b : source) b = static_cast<BYTE>(next());
					PlTimerBindGuard<GpuRgbUnpack> timerGuard(gpu, &unpack, pl_timer_create(gpu));
					unpack.SetTimerForTest(timerGuard.timer);
					double gpuWallMs = 1e30, passMs = 1e30;
					for (int run = 0; run < 8; ++run)
					{
						pl_gpu_finish(gpu);
						const auto t0 = std::chrono::steady_clock::now();
						Assert::IsTrue(unpack.Unpack(encoding, false, source.data(), static_cast<size_t>(state->BytesPerRow()), width, height, rgb.tex, luma.tex));
						pl_gpu_finish(gpu);
						gpuWallMs = std::min(gpuWallMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
						const uint64_t ns = pl_timer_query(gpu, timerGuard.timer);
						if (ns > 0) passMs = std::min(passMs, ns / 1e6);
					}
					Logger::WriteMessage(("GpuRgbUnpack 4K bench: wall " + std::to_string(gpuWallMs) + " ms (pass " + std::to_string(passMs) + " ms)\n").c_str());
				}
			}

			// 4K YUV capture unpack timing (V210, UYVY).
			{
				GpuCaptureUnpack unpack(fixture.Log(), gpu);
				PlTexPairGuard planes(gpu);
				for (const VideoFrameEncoding encoding : { VideoFrameEncoding::V210, VideoFrameEncoding::UYVY })
				{
					const int width = 3840, height = 2160;
					VideoStateComPtr state = new VideoState();
					state->valid = true;
					state->displayMode = std::make_shared<DisplayMode>(width, height, false, 60000, 1001);
					state->videoFrameEncoding = encoding;
					state->colorspace = ColorSpace::REC_709;
					std::vector<BYTE> source(static_cast<size_t>(state->BytesPerFrame()));
					for (BYTE& b : source) b = static_cast<BYTE>(next());
					PlTimerBindGuard<GpuCaptureUnpack> timerGuard(gpu, &unpack, pl_timer_create(gpu));
					unpack.SetTimerForTest(timerGuard.timer);
					double uploadAndPassMs = 1e30, passMs = 1e30;
					for (int run = 0; run < 8; ++run)
					{
						pl_gpu_finish(gpu);
						const auto t0 = std::chrono::steady_clock::now();
						Assert::IsTrue(unpack.Unpack(encoding, source.data(), static_cast<size_t>(state->BytesPerRow()), width, height, planes.tex));
						pl_gpu_finish(gpu);
						uploadAndPassMs = std::min(uploadAndPassMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
						for (uint64_t ns = pl_timer_query(gpu, timerGuard.timer); ns; ns = pl_timer_query(gpu, timerGuard.timer))
							passMs = std::min(passMs, ns / 1e6);
					}
					Logger::WriteMessage(("GpuCaptureUnpack 4K bench: wall " + std::to_string(uploadAndPassMs) + " ms (pass " + std::to_string(passMs) + " ms)\n").c_str());
				}
			}
		}

		// ---- PKG-INA2 (D:\codex\vp-handover\p3-audit\ina2-spec.md s6, red team) -----------------------------------------
		// Assumed API (commit A; the one place to adapt if the coder's names differ is the alias block in the namespace above):
		//   enum class GpuRgbUnpack::RangeOverride : uint8_t { Auto, Full, Limited };
		//   struct GpuRgbUnpack::TextureRepr { bool full; int colorDepth; int bitShift; };   (sample depth always 16)
		//   static TextureRepr GpuRgbUnpack::Repr(VideoFrameEncoding, RangeOverride);
		//   static RangeOverride GpuRgbUnpack::ParseRangeOverride(const std::string&);   ("full", "limited", else Auto)
		//   bool GpuRgbUnpack::Unpack(..., bool lumaOnly = false, pl_tex uploaded = nullptr, RangeOverride range = Auto);
		// Expected texels come from the format definitions (r210 64-960 on 16-bit limited 4096-60160; a 10-bit code in a
		// 16-bit container is the code << 6), never from the kernel's own integer form.

		BEGIN_TEST_METHOD_ATTRIBUTE(Ina2R210FullRangeStoresTheTenBitCodeExactly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ina2R210FullRangeStoresTheTenBitCodeExactly)
		{
			// A1 (IN-A-02): r210 under source_range full. Every 10-bit code on every channel is stored as code << 6 (the
			// spec's table: 0 -> 0, 1 -> 64, ..., 1023 -> 65472), and Repr(R210, Full) is { full, 10, 6 }, so the level
			// libplacebo reads (texel / ((2^10 - 1) << 6)) is code / 1023: 0 is true black and 1023 full white.
			// RED on c9a7edae8 by compile (the new API); the behavioural RED is Ina2R210FullRangeMatchesR10bThroughTheRenderer.
			std::string log;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			fixture.CaptureLog(&log);
			GpuRgbUnpack unpack(fixture.Log(), gpu);
			unpack.SetHostReadableForTest(true);
			const Ina2Frame frame = Ina2Frame::AllCodes(VideoFrameEncoding::R210);
			PlTexGuard rgb(gpu), luma(gpu);
			Assert::IsTrue(unpack.Unpack(VideoFrameEncoding::R210, false, frame.bytes.data(), frame.rowBytes, frame.width, frame.height,
				rgb.tex, luma.tex, false, nullptr, Ina2Range::Full), Ina2Wide("r210 full: " + unpack.Error()).c_str());
			const std::vector<uint16_t> got = Ina2Download(gpu, rgb.tex);
			Assert::IsTrue(static_cast<size_t>(frame.width) * frame.height * 4 == got.size(), L"r210 full: an rgba16 picture");
			const GpuRgbUnpack::TextureRepr repr = GpuRgbUnpack::Repr(VideoFrameEncoding::R210, Ina2Range::Full);
			Assert::IsTrue(repr.full, L"Repr(R210, Full): full range");
			Assert::AreEqual(10, repr.colorDepth, L"Repr(R210, Full): a 10-bit code");
			Assert::AreEqual(6, repr.bitShift, L"Repr(R210, Full): in the high bits of 16 (<< 6)");
			const double top = static_cast<double>(((1 << repr.colorDepth) - 1) << repr.bitShift);
			int checked = 0;
			for (int y = 0; y < frame.height; ++y)
				for (int x = 0; x < frame.width; ++x)
					for (int c = 0; c < 3; ++c)
					{
						const int v = frame.Code(x, y, c);
						const uint16_t texel = got[(static_cast<size_t>(y) * frame.width + x) * 4 + c];
						if (texel != (v << 6))
							Assert::Fail(Ina2Wide("r210 full: code " + std::to_string(v) + " stored as " + std::to_string(texel) +
								", the format definition gives " + std::to_string(v << 6)).c_str());
						const double level = texel / top;
						if (std::fabs(level - v / 1023.0) > 1e-6)
							Assert::Fail(Ina2Wide("r210 full: code " + std::to_string(v) + " reads as level " + std::to_string(level) +
								", not v / 1023").c_str());
						++checked;
					}
			// The spec's table rows, by code (row 1 of the frame carries them on each channel).
			for (int k = 0; k < 9; ++k)
				for (int c = 0; c < 3; ++c)
				{
					const int x = Ina2Frame::TableColumn(k, c);
					Assert::AreEqual(kIna2Codes[k], frame.Code(x, 1, c), L"the table row is where the frame put it");
					Assert::AreEqual(kIna2Codes[k] << 6, static_cast<int>(got[(static_cast<size_t>(frame.width) + x) * 4 + c]),
						Ina2Wide("r210 full table: code " + std::to_string(kIna2Codes[k])).c_str());
				}
			Assert::AreEqual(0.0, got[Ina2Frame::TableColumn(0, 0) * 4 + static_cast<size_t>(frame.width) * 4] / top, L"code 0 is level 0");
			Assert::AreEqual(1.0, got[Ina2Frame::TableColumn(8, 0) * 4 + static_cast<size_t>(frame.width) * 4] / top, L"code 1023 is level 1");
			Assert::AreEqual(frame.width * frame.height * 3, checked, L"every sample checked");
			AssertCleanLibplaceboLog(log);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Ina2R210AutoLimitedAndTheOtherFormatsAreUnchanged)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ina2R210AutoLimitedAndTheOtherFormatsAreUnchanged)
		{
			// A2 (IN-A-02 negative controls, the same GpuRgbUnpack object throughout):
			//  - r210 auto and limited: the c9a7 texels, 4096 + (v - 64) x (60160 - 4096) / (960 - 64) rounded, below-black
			//    and above-white kept (all 1024 codes distinct, no clamp), and Repr { limited, 16, 0 };
			//  - the default argument is Auto, texel for texel;
			//  - r210 full keeps BTB/WTW too: all 1024 codes distinct and in order;
			//  - the r210 matcher luma is byte-identical under auto, full and limited;
			//  - R10b / R10l: the code << 6 in every mode, Repr { mode, 10, 6 };
			//  - R12B / R12L / ARGB / BGRA: texels and luma identical in every mode, Repr depth/shift by the format
			//    (12 / 4, 8 / 8), full under auto (their nominal range), full / limited as forced;
			//  - ParseRangeOverride: "full", "limited", anything else Auto.
			std::string log;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			fixture.CaptureLog(&log);
			GpuRgbUnpack unpack(fixture.Log(), gpu);
			unpack.SetHostReadableForTest(true);
			PlTexGuard rgb(gpu), luma(gpu);
			struct Pictures { std::vector<uint16_t> rgb, luma; };
			auto unpackIn = [&](VideoFrameEncoding e, const Ina2Frame& f, int mode) -> Pictures
			{
				// mode: 0 Auto, 1 Full, 2 Limited, 3 the default argument (no range given).
				const bool ok = mode == 3
					? unpack.Unpack(e, false, f.bytes.data(), f.rowBytes, f.width, f.height, rgb.tex, luma.tex)
					: unpack.Unpack(e, false, f.bytes.data(), f.rowBytes, f.width, f.height, rgb.tex, luma.tex, false, nullptr,
						mode == 0 ? Ina2Range::Auto : mode == 1 ? Ina2Range::Full : Ina2Range::Limited);
				Assert::IsTrue(ok, Ina2Wide(Ina2Name(e) + " mode " + std::to_string(mode) + ": " + unpack.Error()).c_str());
				return Pictures{ Ina2Download(gpu, rgb.tex), Ina2Download(gpu, luma.tex) };
			};
			auto assertRepr = [](VideoFrameEncoding e, Ina2Range range, bool full, int depth, int shift)
			{
				const GpuRgbUnpack::TextureRepr r = GpuRgbUnpack::Repr(e, range);
				const std::string what = Ina2Name(e) + " Repr mode " + std::to_string(static_cast<int>(range));
				Assert::AreEqual(full, r.full, Ina2Wide(what + ": range").c_str());
				Assert::AreEqual(depth, r.colorDepth, Ina2Wide(what + ": color depth").c_str());
				Assert::AreEqual(shift, r.bitShift, Ina2Wide(what + ": bit shift").c_str());
			};

			// r210.
			{
				const Ina2Frame f = Ina2Frame::AllCodes(VideoFrameEncoding::R210);
				const Pictures autoP = unpackIn(VideoFrameEncoding::R210, f, 0), fullP = unpackIn(VideoFrameEncoding::R210, f, 1);
				const Pictures limP = unpackIn(VideoFrameEncoding::R210, f, 2), defP = unpackIn(VideoFrameEncoding::R210, f, 3);
				for (int y = 0; y < f.height; ++y)
					for (int x = 0; x < f.width; ++x)
						for (int c = 0; c < 3; ++c)
						{
							const size_t i = (static_cast<size_t>(y) * f.width + x) * 4 + c;
							const int v = f.Code(x, y, c), want = Ina2R210LimitedTexel(v);
							if (autoP.rgb[i] != want || limP.rgb[i] != want)
								Assert::Fail(Ina2Wide("r210 auto/limited: code " + std::to_string(v) + " gave " + std::to_string(autoP.rgb[i]) +
									" / " + std::to_string(limP.rgb[i]) + ", the c9a7 law gives " + std::to_string(want)).c_str());
						}
				Assert::IsTrue(defP.rgb == autoP.rgb, L"r210: the default argument is Auto, texel for texel");
				// The spec's auto/limited row: 0 -> 91, 1 -> 154, 63 -> 4033, 64 -> 4096, 960 -> 60160, 961 -> 60223, 1023 -> 64102
				// (stated by the spec, cross-checked against the law here, so the law above is the one the spec means).
				const int specAuto[9] = { 91, 154, 4033, 4096, 32128, 58909, 60160, 60223, 64102 };
				for (int k = 0; k < 9; ++k)
					Assert::AreEqual(specAuto[k], Ina2R210LimitedTexel(kIna2Codes[k]), L"the r210 law matches the spec's table");
				// BTB / WTW: the top row carries code x on red, so red must rise strictly with every code in both laws.
				for (int x = 1; x < 1024; ++x)
				{
					if (!(autoP.rgb[static_cast<size_t>(x) * 4] > autoP.rgb[static_cast<size_t>(x - 1) * 4]))
						Assert::Fail(Ina2Wide("r210 auto: codes " + std::to_string(x - 1) + " and " + std::to_string(x) + " not kept apart").c_str());
					if (!(fullP.rgb[static_cast<size_t>(x) * 4] > fullP.rgb[static_cast<size_t>(x - 1) * 4]))
						Assert::Fail(Ina2Wide("r210 full: codes " + std::to_string(x - 1) + " and " + std::to_string(x) + " not kept apart").c_str());
				}
				Assert::IsTrue(autoP.rgb[0] < 4096 && autoP.rgb[1023 * 4] > 60160, L"r210 auto: below-black and above-white kept");
				Assert::IsTrue(fullP.rgb != autoP.rgb, L"control: full and auto differ for r210 (the comparison can see a change)");
				Assert::IsTrue(fullP.luma == autoP.luma && limP.luma == autoP.luma, L"r210: the matcher luma is the same in every mode");
				assertRepr(VideoFrameEncoding::R210, Ina2Range::Auto, false, 16, 0);
				assertRepr(VideoFrameEncoding::R210, Ina2Range::Limited, false, 16, 0);
				assertRepr(VideoFrameEncoding::R210, Ina2Range::Full, true, 10, 6);
			}
			// R10b / R10l: the code << 6 in every mode.
			for (const VideoFrameEncoding e : { VideoFrameEncoding::R10b, VideoFrameEncoding::R10l })
			{
				const Ina2Frame f = Ina2Frame::AllCodes(e);
				for (int mode = 0; mode < 4; ++mode)
				{
					const Pictures p = unpackIn(e, f, mode);
					for (int y = 0; y < f.height; ++y)
						for (int x = 0; x < f.width; ++x)
							for (int c = 0; c < 3; ++c)
							{
								const int v = f.Code(x, y, c);
								if (p.rgb[(static_cast<size_t>(y) * f.width + x) * 4 + c] != (v << 6))
									Assert::Fail(Ina2Wide(Ina2Name(e) + " mode " + std::to_string(mode) + ": code " + std::to_string(v)).c_str());
							}
				}
				assertRepr(e, Ina2Range::Auto, false, 10, 6);
				assertRepr(e, Ina2Range::Limited, false, 10, 6);
				assertRepr(e, Ina2Range::Full, true, 10, 6);
			}
			// R12B / R12L / ARGB / BGRA: random bytes (all legal codes); every mode identical to auto.
			uint32_t seed = 0x1a2b3c4du;
			for (const VideoFrameEncoding e : { VideoFrameEncoding::R12B, VideoFrameEncoding::R12L, VideoFrameEncoding::ARGB_8BIT,
				VideoFrameEncoding::BGRA_8BIT })
			{
				const Ina2Frame f = Ina2Frame::Random(e, seed);
				const Pictures autoP = unpackIn(e, f, 0);
				for (int mode = 1; mode < 4; ++mode)
				{
					const Pictures p = unpackIn(e, f, mode);
					Assert::IsTrue(p.rgb == autoP.rgb, Ina2Wide(Ina2Name(e) + " mode " + std::to_string(mode) + ": texels as auto").c_str());
					Assert::IsTrue(p.luma == autoP.luma, Ina2Wide(Ina2Name(e) + " mode " + std::to_string(mode) + ": luma as auto").c_str());
				}
				const bool eight = e == VideoFrameEncoding::ARGB_8BIT || e == VideoFrameEncoding::BGRA_8BIT;
				const int depth = eight ? 8 : 12, shift = eight ? 8 : 4;
				assertRepr(e, Ina2Range::Auto, true, depth, shift);
				assertRepr(e, Ina2Range::Full, true, depth, shift);
				assertRepr(e, Ina2Range::Limited, false, depth, shift);
			}
			// The setting's parser.
			Assert::IsTrue(GpuRgbUnpack::ParseRangeOverride("full") == Ina2Range::Full, L"parse full");
			Assert::IsTrue(GpuRgbUnpack::ParseRangeOverride("limited") == Ina2Range::Limited, L"parse limited");
			Assert::IsTrue(GpuRgbUnpack::ParseRangeOverride("auto") == Ina2Range::Auto, L"parse auto");
			Assert::IsTrue(GpuRgbUnpack::ParseRangeOverride("") == Ina2Range::Auto, L"parse empty");
			Assert::IsTrue(GpuRgbUnpack::ParseRangeOverride("bogus") == Ina2Range::Auto, L"parse anything else");
			AssertCleanLibplaceboLog(log);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Ina2RgbUnpackFailHookIsReadOncePerObject)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ina2RgbUnpackFailHookIsReadOncePerObject)
		{
			// C0 hook (IN-A-04 test hook): VP_TEST_RGB_UNPACK_FAIL=1 makes Unpack return false ("forced by
			// VP_TEST_RGB_UNPACK_FAIL"), read once per GpuRgbUnpack object in its constructor, never per frame.
			// Controls: an object made without it unpacks (also after the variable is set later), and the failing
			// object keeps failing after the variable is cleared. RED on c9a7edae8 (no hook); GREEN from commit C0.
			std::string log;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			fixture.CaptureLog(&log);
			const Ina2EnvGuard guard("VP_TEST_RGB_UNPACK_FAIL");
			const Ina2Frame f = Ina2Frame::AllCodes(VideoFrameEncoding::R210);
			PlTexGuard rgb(gpu), luma(gpu);
			guard.Set("1");
			GpuRgbUnpack forced(fixture.Log(), gpu);
			guard.Set(nullptr);
			GpuRgbUnpack clean(fixture.Log(), gpu);
			auto unpackWith = [&](GpuRgbUnpack& u) {
				return u.Unpack(VideoFrameEncoding::R210, false, f.bytes.data(), f.rowBytes, f.width, f.height, rgb.tex, luma.tex); };
			Assert::IsTrue(unpackWith(clean), Ina2Wide("control: no variable, the unpack runs: " + clean.Error()).c_str());
			Assert::IsFalse(unpackWith(forced), L"VP_TEST_RGB_UNPACK_FAIL=1 at construction: the unpack fails");
			Assert::IsTrue(forced.Error().find("VP_TEST_RGB_UNPACK_FAIL") != std::string::npos,
				Ina2Wide("the error names the hook: " + forced.Error()).c_str());
			guard.Set("1");
			Assert::IsTrue(unpackWith(clean), L"read once per object: setting it later does not break a running unpack");
			guard.Set(nullptr);
			Assert::IsFalse(unpackWith(forced), L"read once per object: clearing it later does not heal the forced object");
			guard.Set("0");
			GpuRgbUnpack zero(fixture.Log(), gpu);
			Assert::IsTrue(unpackWith(zero), L"only the value 1 forces the failure");
			AssertCleanLibplaceboLog(log);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RgbUnpackRangeAwareLumaBt601AndOddWidthControls)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RgbUnpackRangeAwareLumaBt601AndOddWidthControls)
		{
			std::string log;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			fixture.CaptureLog(&log);
			pl_gpu gpu = fixture.Gpu();

			struct TexGuard
			{
				pl_gpu g = nullptr;
				pl_tex tex = nullptr;
				~TexGuard() { if (g && tex) pl_tex_destroy(g, &tex); }
			};

			GpuRgbUnpack unpack(fixture.Log(), gpu);
			unpack.SetHostReadableForTest(true);
			TexGuard rgb{ gpu, nullptr }, luma{ gpu, nullptr };

			auto downloadY10 = [&](pl_tex tex, int w, int h) -> std::vector<int>
			{
				std::vector<uint16_t> words(static_cast<size_t>(w) * static_cast<size_t>(h), 0u);
				pl_tex_transfer_params dl{};
				dl.tex = tex;
				dl.ptr = words.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"download luma");
				std::vector<int> y10(words.size(), 0);
				for (size_t i = 0; i < words.size(); ++i)
					y10[i] = static_cast<int>(words[i] >> 6);
				return y10;
			};

			// 1. Odd-width 65x8 BGRA_8BIT with RangeOverride::Limited: SetRangeAwareLuma(true) vs (false) control.
			constexpr int kW = 65;
			constexpr int kH = 8;
			constexpr size_t kRowBytes = static_cast<size_t>(kW) * 4u;
			std::vector<uint8_t> bgra(kRowBytes * static_cast<size_t>(kH), 0u);
			auto setBgra = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b)
			{
				uint8_t* p = bgra.data() + static_cast<size_t>(y) * kRowBytes + static_cast<size_t>(x) * 4u;
				p[0] = b;
				p[1] = g;
				p[2] = r;
				p[3] = 255u;
			};
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
					setBgra(x, y, 16u, 16u, 16u);
				setBgra(0, y, 16u, 16u, 16u); // studio black
				setBgra(1, y, 4u, 4u, 4u); // sub-black
				setBgra(2, y, 235u, 235u, 235u); // studio white
				setBgra(3, y, 235u, 16u, 16u); // saturated red
				setBgra(4, y, 16u, 16u, 235u); // saturated blue
				setBgra(64, y, 235u, 235u, 235u); // odd rightmost column
			}

			unpack.SetRangeAwareLuma(true);
			Assert::IsTrue(unpack.Unpack(VideoFrameEncoding::BGRA_8BIT, false, bgra.data(), kRowBytes, kW, kH,
				rgb.tex, luma.tex, false, nullptr, GpuRgbUnpack::RangeOverride::Limited, false),
				Ina2Wide("BGRA limited BT.709 failed: " + unpack.Error()).c_str());
			const std::vector<int> bgraLim709 = downloadY10(luma.tex, kW, kH);
			Assert::AreEqual(64, bgraLim709[0], L"BGRA studio black -> 64");
			Assert::AreEqual(16, bgraLim709[1], L"BGRA sub-black -> 16");
			Assert::AreEqual(940, bgraLim709[2], L"BGRA studio white (rangeAwareLuma=true) -> 940");
			Assert::AreEqual(940, bgraLim709[64], L"odd-width rightmost column x=64 must unpack identically");
			Assert::AreEqual(250, bgraLim709[3], L"BT.709 saturated red luma");
			Assert::AreEqual(127, bgraLim709[4], L"BT.709 saturated blue luma");

			// Same-input negative control: SetRangeAwareLuma(false) keeps nominal full-range Q16 law on BGRA_8BIT.
			unpack.SetRangeAwareLuma(false);
			Assert::IsTrue(unpack.Unpack(VideoFrameEncoding::BGRA_8BIT, false, bgra.data(), kRowBytes, kW, kH,
				rgb.tex, luma.tex, false, nullptr, GpuRgbUnpack::RangeOverride::Limited, false));
			const std::vector<int> bgraLegacy = downloadY10(luma.tex, kW, kH);
			Assert::AreEqual(943, bgraLegacy[2], L"rangeAwareLuma=false uses full-range Q16 law on BGRA (235 -> 943 != 940)");
			Assert::AreNotEqual(bgraLim709[2], bgraLegacy[2]);

			// 2. bt601 = true vs bt601 = false (BT.709) vs bt2020 = true, bt601 = true (BT.2020 precedence).
			unpack.SetRangeAwareLuma(true);
			Assert::IsTrue(unpack.Unpack(VideoFrameEncoding::BGRA_8BIT, false, bgra.data(), kRowBytes, kW, kH,
				rgb.tex, luma.tex, false, nullptr, GpuRgbUnpack::RangeOverride::Limited, true));
			const std::vector<int> bgraLim601 = downloadY10(luma.tex, kW, kH);
			Assert::AreEqual(326, bgraLim601[3], L"BT.601 saturated red luma (326 > BT.709 250)");
			Assert::AreEqual(164, bgraLim601[4], L"BT.601 saturated blue luma (164 > BT.709 127)");

			Assert::IsTrue(unpack.Unpack(VideoFrameEncoding::BGRA_8BIT, true, bgra.data(), kRowBytes, kW, kH,
				rgb.tex, luma.tex, false, nullptr, GpuRgbUnpack::RangeOverride::Limited, true));
			const std::vector<int> bgraLim2020 = downloadY10(luma.tex, kW, kH);
			Assert::AreEqual(294, bgraLim2020[3], L"BT.2020 takes precedence over bt601=true on saturated red");
			Assert::AreEqual(116, bgraLim2020[4], L"BT.2020 takes precedence over bt601=true on saturated blue");

			// 3. Odd-width 65x8 R210 with RangeOverride::Full: SetRangeAwareLuma(true) vs (false) control.
			std::vector<uint8_t> r210(kRowBytes * static_cast<size_t>(kH), 0u);
			auto setR210 = [&](int x, int y, uint32_t r, uint32_t g, uint32_t b)
			{
				const uint32_t word = ((r & 1023u) << 20) | ((g & 1023u) << 10) | (b & 1023u);
				uint8_t* p = r210.data() + static_cast<size_t>(y) * kRowBytes + static_cast<size_t>(x) * 4u;
				p[0] = static_cast<uint8_t>((word >> 24) & 0xFFu);
				p[1] = static_cast<uint8_t>((word >> 16) & 0xFFu);
				p[2] = static_cast<uint8_t>((word >> 8) & 0xFFu);
				p[3] = static_cast<uint8_t>(word & 0xFFu);
			};
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
					setR210(x, y, 64u, 64u, 64u);
				setR210(0, y, 64u, 64u, 64u);
				setR210(1, y, 32u, 32u, 32u);
				setR210(2, y, 960u, 960u, 960u);
				setR210(64, y, 960u, 960u, 960u);
			}

			unpack.SetRangeAwareLuma(true);
			Assert::IsTrue(unpack.Unpack(VideoFrameEncoding::R210, false, r210.data(), kRowBytes, kW, kH,
				rgb.tex, luma.tex, false, nullptr, GpuRgbUnpack::RangeOverride::Full, false));
			const std::vector<int> r210FullAware = downloadY10(luma.tex, kW, kH);
			Assert::AreEqual(64, r210FullAware[0]);
			Assert::AreEqual(32, r210FullAware[1], L"R210 Full with rangeAwareLuma=true preserves code 32");
			Assert::AreEqual(960, r210FullAware[2], L"R210 Full with rangeAwareLuma=true preserves code 960");
			Assert::AreEqual(960, r210FullAware[64], L"R210 odd rightmost column x=64 preserves code 960");

			unpack.SetRangeAwareLuma(false);
			Assert::IsTrue(unpack.Unpack(VideoFrameEncoding::R210, false, r210.data(), kRowBytes, kW, kH,
				rgb.tex, luma.tex, false, nullptr, GpuRgbUnpack::RangeOverride::Full, false));
			const std::vector<int> r210Legacy = downloadY10(luma.tex, kW, kH);
			Assert::AreEqual(33, r210Legacy[1], L"R210 rangeAwareLuma=false uses limited Q20 law on code 32 -> 33");
			Assert::AreEqual(940, r210Legacy[2], L"R210 rangeAwareLuma=false maps code 960 -> 940 != 960");
			Assert::AreNotEqual(r210FullAware[2], r210Legacy[2]);

			AssertCleanLibplaceboLog(log);
		}

		// F105: early GPU capture unpack failure reports a real Error() and engages visible "capture GPU unpack" fallback.
		BEGIN_TEST_METHOD_ATTRIBUTE(P1_F105_CaptureUnpackFailureEngagesVisibleFallbackWithRealError)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P1_F105_CaptureUnpackFailureEngagesVisibleFallbackWithRealError)
		{
			{
				Ina2EnvGuard failOn("VP_TEST_CAPTURE_UNPACK_FAIL");
				failOn.Set("1");
				std::string log;
				TargetLutGpuFixture fixture;
				Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
				fixture.CaptureLog(&log);
				pl_gpu gpu = fixture.Gpu();
				GpuCaptureUnpack unpack(fixture.Log(), gpu);
				const std::vector<uint8_t> raw(256u * 4u, 0x80u);
				pl_tex planes[2] = { nullptr, nullptr };
				const bool ok = unpack.Unpack(VideoFrameEncoding::UYVY, raw.data(), 256u * 2u, 256, 2, planes);
				Assert::IsFalse(ok, L"F105: forced unpack failure must return false");
				Assert::IsFalse(unpack.Error().empty(), L"F105: Error() must explain the failure");
				std::string engagedId;
				std::string engagedReason;
				bool logged = false;
				std::atomic<bool> failed{ false };
				FallbackStatus::Registry reg;
				unpack.FinishSession(ok, VideoFrameEncoding::UYVY, 256, 2, true, logged, failed,
					[&](const char* id, const std::string& reason) {
						engagedId = id ? id : "";
						engagedReason = reason;
						FallbackCatalog::Decision d;
						d.id = engagedId;
						d.engaged = true;
						d.reason = engagedReason;
						FallbackCatalog::Sync(reg, d);
					});
				Assert::IsTrue(failed.load(std::memory_order_acquire), L"F105: failed latch must be set");
				Assert::AreEqual(std::string("capture GPU unpack"), engagedId,
					L"F105: failure must engage visible capture GPU unpack fallback");
				Assert::IsTrue(reg.Engaged("capture GPU unpack"),
					L"F105: FallbackStatus::Registry must record engaged capture GPU unpack fallback");
				Assert::IsFalse(engagedReason.empty());
				pl_tex_destroy(gpu, &planes[0]);
				pl_tex_destroy(gpu, &planes[1]);
			}

			// Negative control: without forced failure, FinishSession(true, ...) leaves failed latch false and engages nothing.
			{
				Ina2EnvGuard failOff("VP_TEST_CAPTURE_UNPACK_FAIL");
				failOff.Set(nullptr);
				std::string log;
				TargetLutGpuFixture fixture;
				Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
				fixture.CaptureLog(&log);
				GpuCaptureUnpack unpack(fixture.Log(), fixture.Gpu());
				bool logged = false;
				bool engaged = false;
				std::atomic<bool> failed{ false };
				FallbackStatus::Registry reg;
				unpack.FinishSession(true, VideoFrameEncoding::UYVY, 256, 2, false, logged, failed,
					[&](const char* id, const std::string& reason) {
						engaged = true;
						FallbackCatalog::Decision d;
						d.id = id ? id : "";
						d.engaged = true;
						d.reason = reason;
						FallbackCatalog::Sync(reg, d);
					});
				Assert::IsFalse(failed.load(std::memory_order_acquire));
				Assert::IsFalse(engaged, L"F105 negative control: successful unpack must not engage fallback");
				Assert::IsFalse(reg.Engaged("capture GPU unpack"));
			}
		}

		// F105 host seam (CaptureImpl.inl compiles only in renderer DLLs, same pattern as HubForgetHostTests):
		//  1) Real EarlyUploadPolicy::Decide(!decision.early) -> FallbackCatalog::EarlyUpload -> FallbackStatus::Registry.
		//  2) Comment-stripped CaptureImpl.inl SyncEarlyUpload !decision.early branch drains worker and clears
		//     stale async flags (earlyOpenPending, earlyOpenFailedAsync, earlyOpenSyncFallbackNeeded) strictly
		//     after drain, closes earlyUpload, and routes through self.SyncFallback(FallbackCatalog::EarlyUpload(...)).
		//  3) UnpackRawPayload wires FinishSession directly to EngageFallback(id, reason).
		BEGIN_TEST_METHOD_ATTRIBUTE(P1_F105_SyncEarlyUploadFallbackAndStaleAsyncFlagsClearedOnDisable)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P1_F105_SyncEarlyUploadFallbackAndStaleAsyncFlagsClearedOnDisable)
		{
			// 1. Runtime policy -> catalog -> registry path.
			{
				EarlyUploadPolicy::Input failIn;
				failIn.mode = EarlyUploadPolicy::Mode::Auto;
				failIn.device = true;
				failIn.slots = 6;
				failIn.frameBytes = static_cast<size_t>(16u) << 20;
				failIn.budgetBytes = static_cast<uint64_t>(8u) << 30;
				failIn.usageBytes = static_cast<uint64_t>(1u) << 30;
				failIn.openFailed = true;
				const EarlyUploadPolicy::Decision failDecision = EarlyUploadPolicy::Decide(failIn);
				Assert::IsFalse(failDecision.early, L"F105: openFailed=true must produce !decision.early");
				const std::string failWhy = failDecision.FallbackReason();
				Assert::IsFalse(failWhy.empty(), L"F105: !decision.early must carry a visible fallback reason");

				FallbackStatus::Registry reg;
				FallbackCatalog::Sync(reg, FallbackCatalog::EarlyUpload(true, false, failWhy));
				Assert::IsTrue(reg.Engaged("early upload"),
					L"F105: SyncFallback(EarlyUpload(true, false, why)) must engage visible early upload fallback");

				// Negative control: healthy policy input produces decision.early == true and clears the entry.
				failIn.openFailed = false;
				const EarlyUploadPolicy::Decision okDecision = EarlyUploadPolicy::Decide(failIn);
				Assert::IsTrue(okDecision.early, L"F105 negative control: healthy input must allow early upload");
				Assert::IsTrue(okDecision.FallbackReason().empty());
				FallbackCatalog::Sync(reg, FallbackCatalog::EarlyUpload(true, true, std::string()));
				Assert::IsFalse(reg.Engaged("early upload"),
					L"F105 negative control: healthy early upload must clear fallback entry");
			}

			// 2. M9 / L6 runtime seam: execute EarlyUploadPolicy::HandleEarlyUploadDisallowed directly.
			{
				EarlyUploadPolicy::Input failIn;
				failIn.mode = EarlyUploadPolicy::Mode::Auto;
				failIn.device = true;
				failIn.slots = 6;
				failIn.frameBytes = static_cast<size_t>(16u) << 20;
				failIn.budgetBytes = static_cast<uint64_t>(8u) << 30;
				failIn.usageBytes = static_cast<uint64_t>(1u) << 30;
				failIn.openFailed = true;
				const EarlyUploadPolicy::Decision failDecision = EarlyUploadPolicy::Decide(failIn);
				Assert::IsFalse(failDecision.early);

				// (a) Normal !decision.early: disables allowed, drains worker strictly BEFORE clearing pending/
				//     failed/syncFallbackNeeded, closes pool, invokes syncFallback with exact reason, does NOT
				//     fire onAsyncFailure.
				std::atomic<bool> earlyOpenAllowed{ true };
				std::atomic<bool> earlyOpenPending{ true };
				std::atomic<bool> earlyOpenFailedAsync{ false };
				std::atomic<bool> earlyOpenSyncFallbackNeeded{ true };
				bool drained = false;
				bool allowedDuringDrain = true;
				bool closed = false;
				int asyncFailureCalls = 0;
				std::string syncFallbackReason;
				const bool hadAsyncFail = EarlyUploadPolicy::HandleEarlyUploadDisallowed(
					failDecision,
					earlyOpenAllowed,
					earlyOpenPending,
					earlyOpenFailedAsync,
					earlyOpenSyncFallbackNeeded,
					[&]() {
						drained = true;
						allowedDuringDrain = earlyOpenAllowed.load(std::memory_order_acquire);
						Assert::IsTrue(earlyOpenPending.load(std::memory_order_acquire),
							L"M9: earlyOpenPending must remain set until after drainWorker returns");
					},
					[&]() { closed = true; },
					[&](const std::string& why) { syncFallbackReason = why; },
					[&]() { ++asyncFailureCalls; });
				Assert::IsFalse(hadAsyncFail, L"M9: no async failure occurred during normal drain");
				Assert::IsTrue(drained && !allowedDuringDrain && closed);
				Assert::IsFalse(earlyOpenAllowed.load(std::memory_order_acquire));
				Assert::IsFalse(earlyOpenPending.load(std::memory_order_acquire));
				Assert::IsFalse(earlyOpenFailedAsync.load(std::memory_order_acquire));
				Assert::IsFalse(earlyOpenSyncFallbackNeeded.load(std::memory_order_acquire));
				Assert::AreEqual(0, asyncFailureCalls, L"M9: onAsyncFailure must not fire when worker did not fail");
				Assert::AreEqual(failDecision.FallbackReason(), syncFallbackReason);

				// (b) L6: worker sets earlyOpenFailedAsync = true INSIDE drainWorker -> HandleEarlyUploadDisallowed
				//     MUST preserve the failure via exchange(), invoke onAsyncFailure ONCE, clear earlyOpenFailedAsync,
				//     and pass a non-empty failure reason to syncFallback (even if decision.FallbackReason() is empty).
				EarlyUploadPolicy::Decision emptyReasonDecision;
				emptyReasonDecision.early = false;
				emptyReasonDecision.reason = EarlyUploadPolicy::Reason::SettingRender;
				Assert::IsTrue(emptyReasonDecision.FallbackReason().empty());
				earlyOpenAllowed.store(true, std::memory_order_release);
				earlyOpenPending.store(true, std::memory_order_release);
				earlyOpenFailedAsync.store(false, std::memory_order_release);
				earlyOpenSyncFallbackNeeded.store(true, std::memory_order_release);
				closed = false;
				asyncFailureCalls = 0;
				syncFallbackReason.clear();
				const bool sawDrainFailure = EarlyUploadPolicy::HandleEarlyUploadDisallowed(
					emptyReasonDecision,
					earlyOpenAllowed,
					earlyOpenPending,
					earlyOpenFailedAsync,
					earlyOpenSyncFallbackNeeded,
					[&]() {
						earlyOpenFailedAsync.store(true, std::memory_order_release);
					},
					[&]() { closed = true; },
					[&](const std::string& why) { syncFallbackReason = why; },
					[&]() { ++asyncFailureCalls; });
				Assert::IsTrue(sawDrainFailure,
					L"L6: async failure landing inside drainWorker must be returned and preserved");
				Assert::IsTrue(closed);
				Assert::AreEqual(1, asyncFailureCalls,
					L"L6: onAsyncFailure must fire once when worker fails during drain");
				Assert::IsFalse(earlyOpenFailedAsync.load(std::memory_order_acquire),
					L"L6: earlyOpenFailedAsync must end false after exchange()");
				Assert::AreEqual(std::string("the second upload device could not be opened"), syncFallbackReason,
					L"L6: syncFallback must receive non-empty failure reason when worker failed during drain");

				// (c) decision.early == true guard: HandleEarlyUploadDisallowed must return false without
				//     draining, closing the pool, or altering any state flags.
				EarlyUploadPolicy::Decision earlyOk;
				earlyOk.early = true;
				earlyOk.reason = EarlyUploadPolicy::Reason::Active;
				earlyOpenAllowed.store(true, std::memory_order_release);
				earlyOpenPending.store(true, std::memory_order_release);
				earlyOpenFailedAsync.store(false, std::memory_order_release);
				earlyOpenSyncFallbackNeeded.store(false, std::memory_order_release);
				bool drainedOnOk = false, closedOnOk = false, syncOnOk = false, asyncOnOk = false;
				Assert::IsFalse(EarlyUploadPolicy::HandleEarlyUploadDisallowed(
					earlyOk,
					earlyOpenAllowed, earlyOpenPending, earlyOpenFailedAsync, earlyOpenSyncFallbackNeeded,
					[&]() { drainedOnOk = true; },
					[&]() { closedOnOk = true; },
					[&](const std::string&) { syncOnOk = true; },
					[&]() { asyncOnOk = true; }));
				Assert::IsFalse(drainedOnOk || closedOnOk || syncOnOk || asyncOnOk,
					L"HandleEarlyUploadDisallowed must be a no-op when decision.early == true");
				Assert::IsTrue(earlyOpenAllowed.load(std::memory_order_acquire) &&
					earlyOpenPending.load(std::memory_order_acquire));
			}

			// Verify UnpackRawPayload wires FinishSession callback directly to EngageFallback,
			// and HandleEarlyUploadDisallowed closePool releases early-upload VRAM (BH1-4).
			const std::string captureImplPath = SettingsTestSupport::RepoRoot() +
				"src\\VP-V\\modules\\input\\capture\\CaptureImpl.inl";
			std::ifstream in(captureImplPath, std::ios::binary);
			Assert::IsTrue(in.is_open(), L"F105: could not open CaptureImpl.inl");
			const std::string rawImpl((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			// L2/F3-01: strip C/C++ comments while skipping string, char, and raw string literals
			// so commented-out code cannot satisfy the assertion and literal "//" or "/*" cannot corrupt scanning.
			// Note: CaptureImpl.inl's host-level VpvCloseEarlyUploadVram / UnpackRawPayload->EngageFallback wiring
			// is not yet exported as a standalone callable seam, so this live-code check complements the runtime
			// EarlyUploadPolicy::HandleEarlyUploadDisallowed assertions above.
			std::string liveImpl;
			liveImpl.reserve(rawImpl.size());
			for (size_t i = 0; i < rawImpl.size(); ++i)
			{
				const char c = rawImpl[i];
				if (c == '/' && i + 1 < rawImpl.size() && rawImpl[i + 1] == '/')
				{
					while (i < rawImpl.size() && rawImpl[i] != '\n') ++i;
					if (i < rawImpl.size()) liveImpl.push_back('\n');
				}
				else if (c == '/' && i + 1 < rawImpl.size() && rawImpl[i + 1] == '*')
				{
					i += 2;
					while (i + 1 < rawImpl.size() && !(rawImpl[i] == '*' && rawImpl[i + 1] == '/')) ++i;
					++i;
					liveImpl.push_back(' ');
				}
				else if (c == 'R' && i + 1 < rawImpl.size() && rawImpl[i + 1] == '"' &&
					(i == 0 || !((rawImpl[i - 1] >= 'a' && rawImpl[i - 1] <= 'z') ||
						(rawImpl[i - 1] >= 'A' && rawImpl[i - 1] <= 'Z') ||
						(rawImpl[i - 1] >= '0' && rawImpl[i - 1] <= '9') ||
						rawImpl[i - 1] == '_')))
				{
					const size_t openParen = rawImpl.find('(', i + 2);
					if (openParen != std::string::npos)
					{
						const std::string delim = rawImpl.substr(i + 2, openParen - (i + 2));
						const std::string closeSeq = ")" + delim + "\"";
						const size_t closePos = rawImpl.find(closeSeq, openParen + 1);
						const size_t endIdx = (closePos != std::string::npos) ? (closePos + closeSeq.size()) : rawImpl.size();
						liveImpl.append(rawImpl, i, endIdx - i);
						i = endIdx - 1;
					}
					else
					{
						liveImpl.push_back(c);
					}
				}
				else if (c == '"' || c == '\'')
				{
					auto isHexDigit = [](char ch) -> bool {
						return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
					};
					const bool isDigitSep = (c == '\'') && i > 0 && i + 1 < rawImpl.size() &&
						isHexDigit(rawImpl[i - 1]) && isHexDigit(rawImpl[i + 1]) &&
						!(i >= 2 && rawImpl[i - 2] == 'u' && rawImpl[i - 1] == '8');
					if (isDigitSep)
					{
						liveImpl.push_back(c);
					}
					else
					{
						const char quote = c;
						liveImpl.push_back(rawImpl[i++]);
						while (i < rawImpl.size())
						{
							liveImpl.push_back(rawImpl[i]);
							if (rawImpl[i] == '\\' && i + 1 < rawImpl.size())
							{
								liveImpl.push_back(rawImpl[++i]);
							}
							else if (rawImpl[i] == quote)
							{
								break;
							}
							++i;
						}
					}
				}
				else
					liveImpl.push_back(c);
			}
			const size_t disallowCall = liveImpl.find("EarlyUploadPolicy::HandleEarlyUploadDisallowed(");
			Assert::IsTrue(disallowCall != std::string::npos,
				L"M9: CaptureImpl.inl must route !decision.early through EarlyUploadPolicy::HandleEarlyUploadDisallowed");
			const size_t closeVram = liveImpl.find("VpvCloseEarlyUploadVram(self);", disallowCall);
			Assert::IsTrue(closeVram != std::string::npos && (closeVram - disallowCall) < 600,
				L"BH1-4: HandleEarlyUploadDisallowed closePool lambda must call VpvCloseEarlyUploadVram(self)");
			const size_t unpackFn = liveImpl.find("VpvHostAccess::ImplState::UnpackRawPayload(");
			Assert::IsTrue(unpackFn != std::string::npos, L"F105: UnpackRawPayload not found in CaptureImpl.inl");
			const size_t finishCall = liveImpl.find("captureUnpack->FinishSession(", unpackFn);
			Assert::IsTrue(finishCall != std::string::npos, L"F105: UnpackRawPayload must call captureUnpack->FinishSession");
			const size_t engageCall = liveImpl.find("EngageFallback(id, reason);", finishCall);
			Assert::IsTrue(engageCall != std::string::npos && (engageCall - finishCall) < 500,
				L"F105: UnpackRawPayload FinishSession callback must engage fallback via EngageFallback(id, reason)");
		}

		// F2-03 pre-fix RED regression test: when failedDuringDrain == true AND decision.FallbackReason()
		// is non-empty, HandleEarlyUploadDisallowed MUST still report the async device-open failure text
		// (combined with FallbackReason) instead of dropping it.
		BEGIN_TEST_METHOD_ATTRIBUTE(F2_03_HandleEarlyUploadDisallowed_PreservesAsyncFailureWithFallbackReason)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F2_03_HandleEarlyUploadDisallowed_PreservesAsyncFailureWithFallbackReason)
		{
			EarlyUploadPolicy::Decision d{};
			d.early = false;
			d.reason = EarlyUploadPolicy::Reason::NoDevice;
			const std::string baseReason = d.FallbackReason();
			Assert::IsFalse(baseReason.empty(),
				L"F2-03 precondition: Reason::NoDevice must produce a non-empty FallbackReason");

			std::atomic<bool> earlyOpenAllowed{ true };
			std::atomic<bool> earlyOpenPending{ true };
			std::atomic<bool> earlyOpenFailedAsync{ false };
			std::atomic<bool> earlyOpenSyncFallbackNeeded{ false };
			bool asyncFailNotified = false;
			std::string reportedReason;

			const bool sawFail = EarlyUploadPolicy::HandleEarlyUploadDisallowed(
				d,
				earlyOpenAllowed, earlyOpenPending, earlyOpenFailedAsync, earlyOpenSyncFallbackNeeded,
				[&]() { earlyOpenFailedAsync.store(true, std::memory_order_release); },
				[&]() {},
				[&](const std::string& why) { reportedReason = why; },
				[&]() { asyncFailNotified = true; });

			Assert::IsTrue(sawFail, L"F2-03: must return true when worker failed during drain");
			Assert::IsTrue(asyncFailNotified, L"F2-03: must invoke onAsyncFailure callback");
			Assert::IsTrue(reportedReason.find(baseReason) != std::string::npos,
				L"F2-03: syncFallback reason must include decision.FallbackReason()");
			Assert::IsTrue(reportedReason.find("the second upload device could not be opened") != std::string::npos,
				L"F2-03: syncFallback reason must preserve async device-open failure text even when FallbackReason() is non-empty");
		}

		// F171: prove frame_analysis_store on vs off has zero effect when consumer demand is active
		// via the real SourceFrameTap::SetStoreDemand -> VpFrameAnalysis::Host applier execution seam
		// (as VP-V renderer/skeleton raises on capture and look-ahead routes).
		BEGIN_TEST_METHOD_ATTRIBUTE(P1_F171_FrameAnalysisStoreOnVsOffNoEffectWhenDemanded)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P1_F171_FrameAnalysisStoreOnVsOffNoEffectWhenDemanded)
		{
			struct ScopedStoreDemand
			{
				const void* owner;
				explicit ScopedStoreDemand(const void* o) : owner(o) {}
				~ScopedStoreDemand() { VpFrameAnalysis::SourceFrameTap::SetStoreDemand(owner, false, std::string()); }
			};

			VpFrameAnalysis::Host host;
			int ownerTag = 0;
			ScopedStoreDemand demandGuard(&ownerTag);
			host.Owner(&ownerTag);

			// Negative control: with NO demand, Configure(false) vs Configure(true) genuinely differs.
			VpFrameAnalysis::SourceFrameTap::SetStoreDemand(&ownerTag, false, std::string());
			Assert::IsFalse(VpFrameAnalysis::SourceFrameTap::StoreDemanded(&ownerTag));
			host.Configure(false, true);
			Assert::IsFalse(host.Enabled(), L"F171 negative control: no demand + configured off => disabled");
			Assert::IsFalse(host.RaisedByDemand());
			host.Configure(true, true);
			Assert::IsTrue(host.Enabled(), L"F171 negative control: no demand + configured on => enabled");
			Assert::IsFalse(host.RaisedByDemand());

			// Real demand execution seam: SourceFrameTap::SetStoreDemand triggers Host's registered applier.
			VpFrameAnalysis::SourceFrameTap::SetStoreDemand(&ownerTag, true, "scene cuts (Bill resets)");
			Assert::IsTrue(VpFrameAnalysis::SourceFrameTap::StoreDemanded(&ownerTag));
			host.Configure(false, true);
			const bool enabledWhenOff = host.Enabled();
			const bool raisedByDemandWhenOff = host.RaisedByDemand();
			Assert::IsTrue(VpFrameAnalysis::SourceFrameTap::StoreRaisedByDemand(&ownerTag),
				L"F171: SourceFrameTap::StoreRaisedByDemand must reflect demand-raised state when configured off");

			host.Configure(true, true);
			const bool enabledWhenOn = host.Enabled();
			const bool raisedByDemandWhenOn = host.RaisedByDemand();

			Assert::IsTrue(enabledWhenOff, L"F171: with active demand, frame_analysis_store=off still runs");
			Assert::IsTrue(raisedByDemandWhenOff, L"F171: store reports RaisedByDemand() when configured off");
			Assert::IsFalse(raisedByDemandWhenOn, L"F171: configured on must clear RaisedByDemand()");
			Assert::AreEqual(enabledWhenOff, enabledWhenOn,
				L"F171: frame_analysis_store on vs off must have zero effect on enabled state under VP-V demand");

			// Withdrawing demand via SourceFrameTap returns control to Configure(false).
			VpFrameAnalysis::SourceFrameTap::SetStoreDemand(&ownerTag, false, std::string());
			host.Configure(false, true);
			Assert::IsFalse(host.Enabled(), L"F171 negative control: withdrawn demand + configured off => disabled");

			// Late-binding seam: demand recorded BEFORE Host::Owner binds still enables Host immediately.
			int lateOwnerTag = 0;
			ScopedStoreDemand lateDemandGuard(&lateOwnerTag);
			VpFrameAnalysis::SourceFrameTap::SetStoreDemand(&lateOwnerTag, true, "scene cuts (Bill resets)");
			VpFrameAnalysis::Host lateHost;
			lateHost.Configure(false, true);
			Assert::IsFalse(lateHost.Enabled(), L"F171 precondition: unbound host is disabled");
			lateHost.Owner(&lateOwnerTag);
			Assert::IsTrue(lateHost.Enabled(), L"F171: pre-recorded SourceFrameTap demand must apply immediately on Owner()");
			Assert::IsTrue(lateHost.RaisedByDemand());
			lateHost.Configure(false, false);
			host.Configure(false, false);
		}
	};
}
