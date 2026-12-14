// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// D5-QK K1: the P13 unpack kernel (the production entry SourceUnpack::UnpackToTarget since LS-IN-CAP item 1) against the
// PRODUCTION CPU decoders, sample for sample:
// AnalysisLumaSource::Sample().luma << 6 for P010 / P210 / v210 / UYVY / HDYC, DvTunnelTapLaw::Tap16 for the DV tunnel.
// Runs on WARP by default (the fixture's device). Fed through a real early-upload style rgba8 texture and through
// the host-bytes route; padded strides, odd and mid-group widths.
#include "pch.h"
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/SourceRingFeed.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/input/capture/CapturePayload.h>
#include <VP-V/modules/input/capture/EarlyUpload.h>
#include <VP-V/modules/input/capture/EarlyUploadHandoff.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/capture/SourceRing.h>
#include <VP-V/modules/input/capture/SourceUnpackGpu.h>
#include <VP-V/modules/input/signal/DvTunnelTapLaw.h>
#include <AnalysisLumaSource.h>
#include <thread>

namespace VideoProcessorTest
{
	TEST_CLASS(SourceUnpackGpuTests)
	{
	public:
		// LS-IN-CAP item 1 (IN-A-05): the harness drives the PRODUCTION entry, SourceUnpack::UnpackToTarget (the one the
		// P13 owner fill calls), into a caller-owned host-readable R16 plane; the SourceUnpackGpu class is not used here.
		struct PlTexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			~PlTexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			PlTexGuard(const PlTexGuard&) = delete;
			PlTexGuard& operator=(const PlTexGuard&) = delete;
			PlTexGuard(pl_gpu g = nullptr, pl_tex t = nullptr) : gpu(g), tex(t) {}
		};

		struct PlDispatchGuard
		{
			pl_dispatch dispatch = nullptr;
			~PlDispatchGuard() { pl_dispatch_destroy(&dispatch); }
			PlDispatchGuard(const PlDispatchGuard&) = delete;
			PlDispatchGuard& operator=(const PlDispatchGuard&) = delete;
			explicit PlDispatchGuard(pl_dispatch d = nullptr) : dispatch(d) {}
		};

		struct Harness
		{
			std::string log;
			TargetLutGpuFixture fixture;
			pl_dispatch dispatch = nullptr;
			pl_tex plane = nullptr;
			pl_gpu gpu = nullptr;
			SourceUnpack::Cause cause = SourceUnpack::Cause::None;
			std::string error;
			uint32_t seed = 0x9e3779b9u;

			bool Init()
			{
				if (!fixture.Create())
					return false;
				fixture.CaptureLog(&log);
				gpu = fixture.Gpu();
				dispatch = pl_dispatch_create(fixture.Log(), gpu);
				return dispatch != nullptr;
			}
			void AssertCleanLog() const { AssertCleanLibplaceboLog(log); }
			~Harness()
			{
				if (gpu)
				{
					pl_tex_destroy(gpu, &plane);
					// The fixture's pl_gpu goes with the harness: drop its cached DV range table first, so a later
					// fixture that happens to get the same pl_gpu address never meets this one's table.
					SourceUnpack::ResetRangeTableCacheForTest(gpu);
				}
				pl_dispatch_destroy(&dispatch);
			}
			uint32_t Next() { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }

			// The caller-owned target: R16 unorm, storable, host-readable, width x height (recreated on a size change).
			bool EnsurePlane(int width, int height)
			{
				pl_fmt r16 = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16,
					static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
				if (!r16 || width <= 0 || height <= 0)
					return false;
				pl_tex_params params{};
				params.w = width;
				params.h = height;
				params.format = r16;
				params.sampleable = true;
				params.storable = true;
				params.host_readable = true;
				return pl_tex_recreate(gpu, &plane, &params);
			}

			// One production unpack into `plane`; false with LastCause() / LastError() as UnpackToTarget reports them.
			bool Unpack(const SourceUnpack::Request& request, const void* data, pl_tex uploaded)
			{
				Assert::IsTrue(EnsurePlane(request.width, request.height), L"cannot create the caller-owned R16 plane");
				return SourceUnpack::UnpackToTarget(gpu, dispatch, request, data, uploaded, plane, &cause, &error);
			}
			SourceUnpack::Cause LastCause() const { return cause; }
			const std::string& LastError() const { return error; }

			std::vector<uint16_t> Download()
			{
				std::vector<uint16_t> samples(static_cast<size_t>(plane->params.w) * plane->params.h);
				pl_tex_transfer_params d{};
				d.tex = plane;
				d.ptr = samples.data();
				Assert::IsTrue(pl_tex_download(gpu, &d), L"plane not host-readable");
				return samples;
			}

			// Runs both routes (host bytes, early-upload texture) and returns the planes.
			void RunBoth(const SourceUnpack::Request& request, const std::vector<uint8_t>& raw,
				const std::function<void(const std::vector<uint16_t>&, const wchar_t*)>& check)
			{
				Assert::IsTrue(Unpack(request, raw.data(), nullptr),
					(L"host route: " + ExtendedRangeGpuProbe::ToWide(LastError())).c_str());
				Assert::AreEqual(request.width, plane->params.w);
				Assert::AreEqual(request.height, plane->params.h);
				check(Download(), L"host route");
				pl_fmt rgba8 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, PL_FMT_CAP_SAMPLEABLE);
				Assert::IsNotNull(rgba8);
				pl_tex_params rp{};
				rp.w = static_cast<int>(request.rowBytes / 4);
				rp.h = request.height;
				rp.format = rgba8;
				rp.sampleable = true;
				rp.host_writable = true;
				PlTexGuard early(gpu, pl_tex_create(gpu, &rp));
				Assert::IsNotNull(early.tex);
				pl_tex_transfer_params up{};
				up.tex = early.tex;
				up.ptr = const_cast<uint8_t*>(raw.data());
				up.row_pitch = request.rowBytes;
				Assert::IsTrue(pl_tex_upload(gpu, &up));
				Assert::IsTrue(Unpack(request, nullptr, early.tex),
					(L"early route: " + ExtendedRangeGpuProbe::ToWide(LastError())).c_str());
				check(Download(), L"early route");
			}
		};

		TEST_METHOD(YuvPackingsMatchTheCpuLumaDecode)
		{
			Harness h;
			Assert::IsTrue(h.Init(), L"Could not create the libplacebo test device");
			struct Case { VideoFrameEncoding enc; AnalysisLumaFormat fmt; SourceUnpack::Packing packing; };
			const Case cases[] = {
				{ VideoFrameEncoding::P010, AnalysisLumaFormat::P010, SourceUnpack::Packing::Planar16 },
				{ VideoFrameEncoding::P210, AnalysisLumaFormat::P210, SourceUnpack::Packing::Planar16 },
				{ VideoFrameEncoding::V210, AnalysisLumaFormat::NativeYuv422, SourceUnpack::Packing::V210 },
				{ VideoFrameEncoding::UYVY, AnalysisLumaFormat::NativeYuv422, SourceUnpack::Packing::Uyvy8 },
				{ VideoFrameEncoding::HDYC, AnalysisLumaFormat::NativeYuv422, SourceUnpack::Packing::Uyvy8 } };
			const int sizes[][2] = { { 64, 36 }, { 66, 10 }, { 70, 9 }, { 129, 7 }, { 1280, 720 }, { 1920, 1080 } };
			int ran = 0;
			for (const Case& c : cases)
				for (const auto& size : sizes)
				{
					const int w = size[0], hgt = size[1];
					if ((w & 1) != 0 || (c.fmt == AnalysisLumaFormat::P010 && (hgt & 1) != 0)) continue;   // the CPU reference (AnalysisLumaSource::IsValid) decodes even widths only, and P010 even heights
					for (const size_t pad : { size_t(0), size_t(8) })
					{
						SourceUnpack::Request req;
						req.packing = c.packing;
						req.width = w;
						req.height = hgt;
						req.chromaSubsampleY = c.fmt == AnalysisLumaFormat::P010 ? 2 : 1;
						req.rowBytes = SourceUnpack::MinRowBytes(c.packing, w) + pad;
						const bool twoPlane = c.fmt == AnalysisLumaFormat::P010 || c.fmt == AnalysisLumaFormat::P210;
						const size_t chromaRows = c.fmt == AnalysisLumaFormat::P010 ? (hgt + 1) / 2 : hgt;
						std::vector<uint8_t> raw(req.rowBytes * (hgt + (twoPlane ? chromaRows : 0)));
						for (auto& b : raw)
							b = static_cast<uint8_t>(h.Next() >> 11);
						AnalysisLumaSource src;
						src.data = raw.data();
						src.dataBytes = raw.size();
						src.width = w;
						src.height = hgt;
						src.rowBytes = req.rowBytes;
						src.chromaRowBytes = req.rowBytes;
						src.format = c.fmt;
						src.encoding = c.enc;
						Assert::IsTrue(src.IsValid(), L"the CPU source rejected the case");
						std::wstring name = std::to_wstring(static_cast<int>(c.enc)) + L" " + std::to_wstring(w) + L"x" +
							std::to_wstring(hgt) + L" pad" + std::to_wstring(pad);
						h.RunBoth(req, raw, [&](const std::vector<uint16_t>& got, const wchar_t* route)
						{
							for (int y = 0; y < hgt; ++y)
								for (int x = 0; x < w; ++x)
								{
									AnalysisLumaSample s;
									Assert::IsTrue(src.Sample(x, y, s));
									const uint16_t want = static_cast<uint16_t>(s.luma << 6);
									if (got[static_cast<size_t>(y) * w + x] != want)
										Assert::Fail((name + L" " + route + L": differs at (" + std::to_wstring(x) + L", " +
											std::to_wstring(y) + L")").c_str());
								}
						});
						++ran;
					}
				}
			Assert::IsTrue(ran > 40);
			h.AssertCleanLog();
		}

		// Independent ITU-R BT.2100 12-bit narrow-range integer law (studio black 256, excursion 3504, full-range white 4095).
		static uint16_t IndependentBt2100Limited12(uint32_t code12)
		{
			return static_cast<uint16_t>(256u + (static_cast<uint64_t>(code12) * 3504u + 2047u) / 4095u);
		}

		// Independent wire-bit packer written directly from HDMI 1.4a section 6.5.4 and R210 / R10b / R10l container specs
		// (zero calls to DolbyVisionTunnelUnpackReference::ContainerBigEndian / ContainerShift).
		static void PackWireDvTunnelWord(uint8_t out[4], VideoFrameEncoding container, int alignment,
			uint16_t intensity12, uint16_t chroma12, uint32_t junkBits)
		{
			const uint32_t r8 = (static_cast<uint32_t>(chroma12) >> 4) & 0xFFu;
			const uint32_t g8 = (static_cast<uint32_t>(intensity12) >> 4) & 0xFFu;
			const uint32_t b8 = ((static_cast<uint32_t>(chroma12) & 0xFu) << 4) | (static_cast<uint32_t>(intensity12) & 0xFu);
			const uint32_t jR = junkBits & 3u;
			const uint32_t jG = (junkBits >> 2) & 3u;
			const uint32_t jB = (junkBits >> 4) & 3u;
			const uint32_t jPad = (junkBits >> 6) & 3u;
			const bool highAligned = (alignment == 1);
			const uint32_t r10 = highAligned ? ((r8 << 2) | jR) : ((jR << 8) | r8);
			const uint32_t g10 = highAligned ? ((g8 << 2) | jG) : ((jG << 8) | g8);
			const uint32_t b10 = highAligned ? ((b8 << 2) | jB) : ((jB << 8) | b8);
			const uint32_t word = (container == VideoFrameEncoding::R210)
				? ((jPad << 30) | (r10 << 20) | (g10 << 10) | b10)
				: ((r10 << 22) | (g10 << 12) | (b10 << 2) | jPad);
			if (container != VideoFrameEncoding::R10l)
			{
				out[0] = static_cast<uint8_t>((word >> 24) & 0xFFu);
				out[1] = static_cast<uint8_t>((word >> 16) & 0xFFu);
				out[2] = static_cast<uint8_t>((word >> 8) & 0xFFu);
				out[3] = static_cast<uint8_t>(word & 0xFFu);
			}
			else
			{
				out[0] = static_cast<uint8_t>(word & 0xFFu);
				out[1] = static_cast<uint8_t>((word >> 8) & 0xFFu);
				out[2] = static_cast<uint8_t>((word >> 16) & 0xFFu);
				out[3] = static_cast<uint8_t>((word >> 24) & 0xFFu);
			}
		}

		// Independent wire-bit unpacker (for arbitrary random padded DV words in 4K test).
		static uint16_t UnpackWireDvTap16(const uint8_t p[4], VideoFrameEncoding container, int alignment, bool fullRange)
		{
			const uint32_t word = (container != VideoFrameEncoding::R10l)
				? ((uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]))
				: ((uint32_t(p[3]) << 24) | (uint32_t(p[2]) << 16) | (uint32_t(p[1]) << 8) | uint32_t(p[0]));
			const uint32_t g10 = (container == VideoFrameEncoding::R210) ? ((word >> 10) & 0x3FFu) : ((word >> 12) & 0x3FFu);
			const uint32_t b10 = (container == VideoFrameEncoding::R210) ? (word & 0x3FFu) : ((word >> 2) & 0x3FFu);
			const uint32_t g8 = (alignment == 1) ? ((g10 >> 2) & 0xFFu) : (g10 & 0xFFu);
			const uint32_t b8 = (alignment == 1) ? ((b10 >> 2) & 0xFFu) : (b10 & 0xFFu);
			const uint32_t code12 = (g8 << 4) | (b8 & 0xFu);
			const uint16_t tap12 = fullRange ? IndependentBt2100Limited12(code12) : static_cast<uint16_t>(code12);
			return static_cast<uint16_t>(tap12 << 4);
		}

		TEST_METHOD(DvTunnelMatchesTheTapLawForEveryIntensity)
		{
			Harness h;
			Assert::IsTrue(h.Init(), L"Could not create the libplacebo test device");
			int ran = 0;
			for (const VideoFrameEncoding container : { VideoFrameEncoding::R210, VideoFrameEncoding::R10b, VideoFrameEncoding::R10l })
				for (const int alignment : { 1, 2 })
					for (const bool full : { false, true })
					{
						const int w = 128, hgt = 33;   // 4224 pixels: every 12-bit intensity appears
						SourceUnpack::Request req;
						req.packing = SourceUnpack::Packing::DvTunnel;
						req.width = w;
						req.height = hgt;
						req.rowBytes = static_cast<size_t>(w) * 4 + 8;
						req.container = container;
						req.rgbBitAlignment = alignment;
						req.fullRange = full;
						std::vector<uint8_t> raw(req.rowBytes * hgt);
						for (auto& b : raw)
							b = static_cast<uint8_t>(h.Next() >> 9);
						// Pixel n carries intensity code n (mod 4096) via the independent wire-bit packer.
						for (int y = 0; y < hgt; ++y)
							for (int x = 0; x < w; ++x)
							{
								const uint32_t code = static_cast<uint32_t>(y * w + x) % 4096u;
								uint8_t* p = raw.data() + req.rowBytes * y + static_cast<size_t>(x) * 4;
								const uint16_t chroma12 = static_cast<uint16_t>(h.Next() & 0xFFFu);
								PackWireDvTunnelWord(p, container, alignment, static_cast<uint16_t>(code), chroma12, h.Next());
								Assert::AreEqual(code, uint32_t(DvTunnelTapLaw::Code12(p, container, alignment)), L"the test word does not carry its code");
							}
						h.RunBoth(req, raw, [&](const std::vector<uint16_t>& got, const wchar_t* route)
						{
							for (int y = 0; y < hgt; ++y)
								for (int x = 0; x < w; ++x)
								{
									const uint32_t code = static_cast<uint32_t>(y * w + x) % 4096u;
									const uint16_t want12 = full ? IndependentBt2100Limited12(code) : static_cast<uint16_t>(code);
									const uint16_t want = static_cast<uint16_t>(want12 << 4);
									if (got[static_cast<size_t>(y) * w + x] != want)
										Assert::Fail((std::wstring(route) + L": DV tap differs at (" + std::to_wstring(x) + L", " +
											std::to_wstring(y) + L")").c_str());
								}
						});
						++ran;
					}
			Assert::AreEqual(12, ran);
			h.AssertCleanLog();
		}

		// One yuv case against the CPU decode (the same compare as YuvPackingsMatchTheCpuLumaDecode, used by the 4K / 8K cases).
		static void RunYuvCase(Harness& h, VideoFrameEncoding enc, AnalysisLumaFormat fmt, SourceUnpack::Packing packing, int w, int hgt, size_t pad)
		{
			SourceUnpack::Request req;
			req.packing = packing;
			req.width = w;
			req.height = hgt;
			req.chromaSubsampleY = fmt == AnalysisLumaFormat::P010 ? 2 : 1;
			req.rowBytes = SourceUnpack::MinRowBytes(packing, w) + pad;
			const bool twoPlane = fmt == AnalysisLumaFormat::P010 || fmt == AnalysisLumaFormat::P210;
			const size_t chromaRows = fmt == AnalysisLumaFormat::P010 ? (hgt + 1) / 2 : hgt;
			std::vector<uint8_t> raw(req.rowBytes * (hgt + (twoPlane ? chromaRows : 0)));
			for (auto& b : raw)
				b = static_cast<uint8_t>(h.Next() >> 11);
			AnalysisLumaSource src;
			src.data = raw.data();
			src.dataBytes = raw.size();
			src.width = w;
			src.height = hgt;
			src.rowBytes = req.rowBytes;
			src.chromaRowBytes = req.rowBytes;
			src.format = fmt;
			src.encoding = enc;
			Assert::IsTrue(src.IsValid(), L"the CPU source rejected the case");
			const std::wstring name = std::to_wstring(static_cast<int>(enc)) + L" " + std::to_wstring(w) + L"x" +
				std::to_wstring(hgt) + L" pad" + std::to_wstring(pad);
			h.RunBoth(req, raw, [&](const std::vector<uint16_t>& got, const wchar_t* route)
			{
				for (int y = 0; y < hgt; ++y)
					for (int x = 0; x < w; ++x)
					{
						AnalysisLumaSample s;
						Assert::IsTrue(src.Sample(x, y, s));
						const uint16_t want = static_cast<uint16_t>(s.luma << 6);
						if (got[static_cast<size_t>(y) * w + x] != want)
							Assert::Fail((name + L" " + route + L": differs at (" + std::to_wstring(x) + L", " +
								std::to_wstring(y) + L")").c_str());
					}
			});
		}

		// D5-QK K1 SHOULD 1 (brief s4, rule 6): the production frame sizes. 4K for every yuv packing, padded stride.
		TEST_METHOD(YuvPackingsMatchTheCpuLumaDecodeAt4K)
		{
			Harness h;
			Assert::IsTrue(h.Init(), L"Could not create the libplacebo test device");
			RunYuvCase(h, VideoFrameEncoding::P010, AnalysisLumaFormat::P010, SourceUnpack::Packing::Planar16, 3840, 2160, 8);
			RunYuvCase(h, VideoFrameEncoding::P210, AnalysisLumaFormat::P210, SourceUnpack::Packing::Planar16, 3840, 2160, 8);
			RunYuvCase(h, VideoFrameEncoding::V210, AnalysisLumaFormat::NativeYuv422, SourceUnpack::Packing::V210, 3840, 2160, 8);
			RunYuvCase(h, VideoFrameEncoding::UYVY, AnalysisLumaFormat::NativeYuv422, SourceUnpack::Packing::Uyvy8, 3840, 2160, 8);
			RunYuvCase(h, VideoFrameEncoding::HDYC, AnalysisLumaFormat::NativeYuv422, SourceUnpack::Packing::Uyvy8, 3840, 2160, 8);
			h.AssertCleanLog();
		}

		// One 8K case (v210: the most involved field mapping; 7680 is a whole number of six-pixel groups).
		TEST_METHOD(V210MatchesTheCpuLumaDecodeAt8K)
		{
			Harness h;
			Assert::IsTrue(h.Init(), L"Could not create the libplacebo test device");
			RunYuvCase(h, VideoFrameEncoding::V210, AnalysisLumaFormat::NativeYuv422, SourceUnpack::Packing::V210, 7680, 4320, 0);
			h.AssertCleanLog();
		}

		// One 4K DV tunnel case per range: arbitrary frame bytes, every pixel against the tap law.
		TEST_METHOD(DvTunnelMatchesTheTapLawAt4K)
		{
			Harness h;
			Assert::IsTrue(h.Init(), L"Could not create the libplacebo test device");
			struct DvCase { VideoFrameEncoding container; int alignment; bool full; };
			const DvCase cases[] = { { VideoFrameEncoding::R210, 1, false }, { VideoFrameEncoding::R10l, 2, true } };
			for (const DvCase& c : cases)
			{
				const int w = 3840, hgt = 2160;
				SourceUnpack::Request req;
				req.packing = SourceUnpack::Packing::DvTunnel;
				req.width = w;
				req.height = hgt;
				req.rowBytes = static_cast<size_t>(w) * 4 + 8;
				req.container = c.container;
				req.rgbBitAlignment = c.alignment;
				req.fullRange = c.full;
				std::vector<uint8_t> raw(req.rowBytes * hgt);
				for (auto& b : raw)
					b = static_cast<uint8_t>(h.Next() >> 9);
				h.RunBoth(req, raw, [&](const std::vector<uint16_t>& got, const wchar_t* route)
				{
					for (int y = 0; y < hgt; ++y)
						for (int x = 0; x < w; ++x)
						{
							const uint8_t* p = raw.data() + req.rowBytes * y + static_cast<size_t>(x) * 4;
							const uint16_t want = UnpackWireDvTap16(p, c.container, c.alignment, c.full);
							if (got[static_cast<size_t>(y) * w + x] != want)
								Assert::Fail((std::wstring(route) + L": 4K DV tap differs at (" + std::to_wstring(x) + L", " +
									std::to_wstring(y) + L")").c_str());
						}
				});
			}
			h.AssertCleanLog();
		}

		TEST_METHOD(RefusalsNameTheirCauseAndKeepSourceBits)
		{
			using namespace SourceUnpack;
			Assert::AreEqual(10, SourceBits(Packing::Planar16));
			Assert::AreEqual(10, SourceBits(Packing::V210));
			Assert::AreEqual(8, SourceBits(Packing::Uyvy8));
			Assert::AreEqual(12, SourceBits(Packing::DvTunnel));
			Request r;
			r.packing = Packing::Planar16;
			r.width = 64;
			r.height = 8;
			r.rowBytes = 128;
			Assert::IsTrue(Validate(r) == Cause::None);
			r.rowBytes = 126;
			Assert::IsTrue(Validate(r) == Cause::BadGeometry);
			r.rowBytes = 64;
			Assert::IsTrue(Validate(r) == Cause::BadGeometry);
			r.packing = Packing::DvTunnel;
			r.rowBytes = 256;
			r.container = Vpv::FileEncoding::kNv12;
			Assert::IsTrue(Validate(r) == Cause::DvContainer);
			r.container = VideoFrameEncoding::R210;
			r.rgbBitAlignment = 3;
			Assert::IsTrue(Validate(r) == Cause::DvAlignment);
			r.rgbBitAlignment = 1;
			r.width = 63;
			Assert::IsTrue(Validate(r) == Cause::BadGeometry);
			Assert::AreEqual(std::string("dv container"), std::string(CauseName(Cause::DvContainer)));

			// Geometry the CPU reference (AnalysisLumaSource::IsValid) does not decode: odd widths, odd P010 heights.
			for (const Packing packing : { Packing::Planar16, Packing::V210, Packing::Uyvy8 })
			{
				Request odd;
				odd.packing = packing;
				odd.width = 65;
				odd.height = 8;
				odd.rowBytes = 1024;   // ample, so only the odd width can refuse
				Assert::IsTrue(Validate(odd) == Cause::BadGeometry, L"odd width must be refused");
				Assert::AreEqual(std::string("geometry"), std::string(CauseName(Validate(odd))));
			}
			Request p010;
			p010.packing = Packing::Planar16;
			p010.width = 64;
			p010.height = 9;
			p010.rowBytes = 128;
			p010.chromaSubsampleY = 2;
			Assert::IsTrue(Validate(p010) == Cause::BadGeometry, L"odd P010 height must be refused");
			Assert::AreEqual(std::string("geometry"), std::string(CauseName(Validate(p010))));
			p010.height = 8;
			Assert::IsTrue(Validate(p010) == Cause::None, L"even P010 height is accepted");
			p010.chromaSubsampleY = 0;
			Assert::IsTrue(Validate(p010) == Cause::BadGeometry, L"chromaSubsampleY 0 must be refused");
			Assert::AreEqual(std::string("geometry"), std::string(CauseName(Validate(p010))));
			Request p210;
			p210.packing = Packing::Planar16;
			p210.width = 64;
			p210.height = 9;
			p210.rowBytes = 128;
			p210.chromaSubsampleY = 1;
			Assert::IsTrue(Validate(p210) == Cause::None, L"odd P210 height is accepted");

			// W23-NEON-L2 (S2-M3): full-range YUV packings must refuse visibly with Cause::FullRangeYuv ("full-range yuv"),
			// while DvTunnel with fullRange == true stays accepted.
			Assert::AreEqual(std::string("full-range yuv"), std::string(CauseName(Cause::FullRangeYuv)));
			for (const Packing yuvPacking : { Packing::Planar16, Packing::V210, Packing::Uyvy8 })
			{
				Request fullYuv;
				fullYuv.packing = yuvPacking;
				fullYuv.width = 64;
				fullYuv.height = 8;
				fullYuv.rowBytes = 256;
				fullYuv.fullRange = true;
				Assert::IsTrue(Validate(fullYuv) == Cause::FullRangeYuv, L"full-range YUV must refuse on GPU unpack");
			}
			Request dvFull;
			dvFull.packing = Packing::DvTunnel;
			dvFull.container = VideoFrameEncoding::R210;
			dvFull.rgbBitAlignment = 1;
			dvFull.width = 64;
			dvFull.height = 8;
			dvFull.rowBytes = 256;
			dvFull.fullRange = true;
			Assert::IsTrue(Validate(dvFull) == Cause::None, L"positive control: full-range DvTunnel is accepted");

			// Cause::UploadedSizeDiffers & Cause::FullRangeYuv through the production UnpackToTarget on WARP: the cause and
			// the error text are populated.
			Harness h;
			Assert::IsTrue(h.Init(), L"Could not create the libplacebo test device");
			{
				Request fullReq;
				fullReq.packing = Packing::Planar16;
				fullReq.width = 64;
				fullReq.height = 8;
				fullReq.rowBytes = 128;
				fullReq.fullRange = true;
				std::vector<uint8_t> raw(128 * 8, 0);
				Assert::IsFalse(h.Unpack(fullReq, raw.data(), nullptr));
				Assert::IsTrue(h.LastCause() == Cause::FullRangeYuv);
				Assert::AreEqual(std::string("full-range yuv"), h.LastError());
			}
			{
				Assert::AreEqual(std::string("uploaded size"), std::string(CauseName(Cause::UploadedSizeDiffers)));
				pl_fmt rgba8 = pl_find_fmt(h.gpu, PL_FMT_UNORM, 4, 8, 8, PL_FMT_CAP_SAMPLEABLE);
				Assert::IsNotNull(rgba8);
				Request validReq;
				validReq.packing = Packing::Planar16;
				validReq.width = 64;
				validReq.height = 8;
				validReq.rowBytes = 128;   // expects uploaded width == 32 texels and height >= 8

				const int badDims[2][2] = { { 30, 8 }, { 32, 6 } };
				for (const auto& dim : badDims)
				{
					pl_tex_params tp{};
					tp.w = dim[0];
					tp.h = dim[1];
					tp.format = rgba8;
					tp.sampleable = true;
					PlTexGuard badUploaded(h.gpu, pl_tex_create(h.gpu, &tp));
					Assert::IsNotNull(badUploaded.tex);
					const bool ok = h.Unpack(validReq, nullptr, badUploaded.tex);
					Assert::IsFalse(ok, L"mismatched uploaded texture dimensions must fail UnpackToTarget");
					Assert::IsTrue(h.LastCause() == Cause::UploadedSizeDiffers);
					Assert::IsFalse(h.LastError().empty());
				}
			}
			h.AssertCleanLog();
		}

		// One luma sample decoded from the format definitions (never from the kernel's GLSL), MSB-aligned in 16 bits:
		//   Planar16  P010 / P210 little-endian word16, the 10-bit code is its top ten bits: (w >> 6) << 6
		//   V210      SMPTE v210 group of six pixels in four little-endian words: Y0 w0[10..19], Y1 w1[0..9], Y2 w1[20..29],
		//             Y3 w2[10..19], Y4 w3[0..9], Y5 w3[20..29]; code << 6
		//   Uyvy8     U Y0 V Y1 per four bytes; byte << 8
		//   DvTunnel  the independent wire-bit unpacker above (HDMI 1.4a 6.5.4, BT.2100 narrow law for full range)
		static uint16_t IndependentLuma16(const SourceUnpack::Request& req, const std::vector<uint8_t>& raw, int x, int y)
		{
			const uint8_t* row = raw.data() + req.rowBytes * static_cast<size_t>(y);
			auto word32 = [row](size_t byteOffset) {
				return uint32_t(row[byteOffset]) | (uint32_t(row[byteOffset + 1]) << 8) | (uint32_t(row[byteOffset + 2]) << 16) |
					(uint32_t(row[byteOffset + 3]) << 24);
			};
			switch (req.packing)
			{
			case SourceUnpack::Packing::Planar16:
			{
				const uint32_t w16 = uint32_t(row[size_t(x) * 2]) | (uint32_t(row[size_t(x) * 2 + 1]) << 8);
				return static_cast<uint16_t>((w16 >> 6) << 6);
			}
			case SourceUnpack::Packing::V210:
			{
				static const int kYWord[6] = { 0, 1, 1, 2, 3, 3 };
				static const int kYShift[6] = { 10, 0, 20, 10, 0, 20 };
				const int k = x % 6;
				const uint32_t w = word32(size_t(x / 6) * 16 + size_t(kYWord[k]) * 4);
				return static_cast<uint16_t>(((w >> kYShift[k]) & 1023u) << 6);
			}
			case SourceUnpack::Packing::Uyvy8:
				return static_cast<uint16_t>(uint32_t(row[size_t(x / 2) * 4 + ((x & 1) != 0 ? 3 : 1)]) << 8);
			default:
				return UnpackWireDvTap16(row + size_t(x) * 4, req.container, req.rgbBitAlignment, req.fullRange);
			}
		}

		// W5-4a (G5 / G8 / SA10): SourceUnpack::UnpackToTarget unpacks directly into a caller-owned R16 unorm storable
		// texture across 8-bit Uyvy8, 10-bit Planar16 / V210, and 12-bit DvTunnel (limited + full-range) bit-for-bit
		// against an independent decode of the format definitions (IndependentLuma16; LS-IN-CAP item 1 retired the
		// SourceUnpackGpu::Unpack parity reference) and zero target reallocation; negative controls verify non-storable,
		// wrong-dimension, and full-range YUV targets fail closed with named Causes.
		TEST_METHOD(UnpackToTargetWritesCallerOwnedR16AcrossBitDepthsAndRefusesInvalidTargets)
		{
			Harness h;
			Assert::IsTrue(h.Init(), L"Could not create the libplacebo test device");
			PlDispatchGuard dispatchGuard(pl_dispatch_create(h.fixture.Log(), h.gpu));
			pl_dispatch dispatch = dispatchGuard.dispatch;
			Assert::IsNotNull(dispatch, L"caller pl_dispatch");
			pl_fmt r16 = pl_find_fmt(h.gpu, PL_FMT_UNORM, 1, 16, 16,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
			pl_fmt rgba8 = pl_find_fmt(h.gpu, PL_FMT_UNORM, 4, 8, 8, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(r16);
			Assert::IsNotNull(rgba8);

			const int w = 96, hgt = 16;
			pl_tex_params dstParams{};
			dstParams.w = w;
			dstParams.h = hgt;
			dstParams.format = r16;
			dstParams.sampleable = true;
			dstParams.storable = true;
			dstParams.host_readable = true;
			PlTexGuard callerDstGuard(h.gpu, pl_tex_create(h.gpu, &dstParams));
			pl_tex callerDst = callerDstGuard.tex;
			Assert::IsNotNull(callerDst);
			const pl_tex originalDstPtr = callerDst;

			struct DepthCase
			{
				SourceUnpack::Packing packing;
				VideoFrameEncoding container;
				int chromaSubY;
				bool fullRange;
				int expectedBits;
			};
			const DepthCase cases[] = {
				{ SourceUnpack::Packing::Uyvy8, VideoFrameEncoding::UYVY, 1, false, 8 },
				{ SourceUnpack::Packing::Planar16, VideoFrameEncoding::P010, 2, false, 10 },
				{ SourceUnpack::Packing::V210, VideoFrameEncoding::V210, 1, false, 10 },
				{ SourceUnpack::Packing::DvTunnel, VideoFrameEncoding::R210, 1, false, 12 },
				{ SourceUnpack::Packing::DvTunnel, VideoFrameEncoding::R10l, 1, true, 12 }
			};

			for (const DepthCase& dc : cases)
			{
				Assert::AreEqual(dc.expectedBits, SourceUnpack::SourceBits(dc.packing), L"G8 canonical SourceBits per packing");
				SourceUnpack::Request req;
				req.packing = dc.packing;
				req.width = w;
				req.height = hgt;
				req.rowBytes = SourceUnpack::MinRowBytes(dc.packing, w) + 8;
				req.container = dc.container;
				req.rgbBitAlignment = 1;
				req.fullRange = dc.fullRange;
				req.chromaSubsampleY = dc.chromaSubY;

				std::vector<uint8_t> raw(req.rowBytes * hgt);
				for (uint8_t& b : raw)
					b = static_cast<uint8_t>(h.Next() >> 10);

				pl_tex_params rp{};
				rp.w = static_cast<int>(req.rowBytes / 4);
				rp.h = hgt;
				rp.format = rgba8;
				rp.sampleable = true;
				rp.host_writable = true;
				PlTexGuard early(h.gpu, pl_tex_create(h.gpu, &rp));
				Assert::IsNotNull(early.tex);
				pl_tex_transfer_params up{};
				up.tex = early.tex;
				up.ptr = raw.data();
				up.row_pitch = req.rowBytes;
				Assert::IsTrue(pl_tex_upload(h.gpu, &up));

				// The reference: each sample decoded here from the format definitions (IndependentLuma16), not by a
				// second run of the kernel.
				std::vector<uint16_t> refSamples(static_cast<size_t>(w) * hgt, 0u);
				for (int y = 0; y < hgt; ++y)
					for (int x = 0; x < w; ++x)
						refSamples[static_cast<size_t>(y) * w + x] = IndependentLuma16(req, raw, x, y);

				SourceUnpack::Cause cause = SourceUnpack::Cause::Count;
				std::string err = "stale";
				Assert::IsTrue(SourceUnpack::UnpackToTarget(h.gpu, dispatch, req, nullptr, early.tex, callerDst, &cause, &err));
				Assert::IsTrue(cause == SourceUnpack::Cause::None);
				Assert::IsTrue(err.empty());
				Assert::IsTrue(callerDst == originalDstPtr, L"caller-owned target texture handle untouched");

				std::vector<uint16_t> gotSamples(static_cast<size_t>(w) * hgt, 0u);
				pl_tex_transfer_params dl{};
				dl.tex = callerDst;
				dl.ptr = gotSamples.data();
				Assert::IsTrue(pl_tex_download(h.gpu, &dl));
				Assert::AreEqual(refSamples.size(), gotSamples.size());
				Assert::AreEqual(0, std::memcmp(refSamples.data(), gotSamples.data(), gotSamples.size() * sizeof(uint16_t)),
					L"UnpackToTarget matches the independent format decode bit-for-bit");
			}

			// Negative controls on the exact same UnpackToTarget entry point:
			SourceUnpack::Request validReq;
			validReq.packing = SourceUnpack::Packing::Planar16;
			validReq.width = w;
			validReq.height = hgt;
			validReq.rowBytes = SourceUnpack::MinRowBytes(SourceUnpack::Packing::Planar16, w);
			std::vector<uint8_t> rawBytes(validReq.rowBytes * hgt, 0x40u);

			// (1) Non-storable target texture -> Cause::OutputCreateFailed.
			pl_tex_params nonStorableParams = dstParams;
			nonStorableParams.storable = false;
			PlTexGuard nonStorableDst(h.gpu, pl_tex_create(h.gpu, &nonStorableParams));
			Assert::IsNotNull(nonStorableDst.tex);
			SourceUnpack::Cause badCause = SourceUnpack::Cause::None;
			std::string badErr;
			Assert::IsFalse(SourceUnpack::UnpackToTarget(h.gpu, dispatch, validReq, rawBytes.data(), nullptr, nonStorableDst.tex, &badCause, &badErr));
			Assert::IsTrue(badCause == SourceUnpack::Cause::OutputCreateFailed, L"negative control: non-storable target refused");
			Assert::IsFalse(badErr.empty());

			// (2) Wrong-size target texture -> Cause::OutputCreateFailed.
			pl_tex_params wrongSizeParams = dstParams;
			wrongSizeParams.w = w - 2;
			PlTexGuard wrongSizeDst(h.gpu, pl_tex_create(h.gpu, &wrongSizeParams));
			Assert::IsNotNull(wrongSizeDst.tex);
			badCause = SourceUnpack::Cause::None;
			Assert::IsFalse(SourceUnpack::UnpackToTarget(h.gpu, dispatch, validReq, rawBytes.data(), nullptr, wrongSizeDst.tex, &badCause, &badErr));
			Assert::IsTrue(badCause == SourceUnpack::Cause::OutputCreateFailed, L"negative control: mismatched target dimensions refused");

			// (3) Full-range YUV -> Cause::FullRangeYuv.
			SourceUnpack::Request fullYuvReq = validReq;
			fullYuvReq.fullRange = true;
			badCause = SourceUnpack::Cause::None;
			Assert::IsFalse(SourceUnpack::UnpackToTarget(h.gpu, dispatch, fullYuvReq, rawBytes.data(), nullptr, callerDst, &badCause, &badErr));
			Assert::IsTrue(badCause == SourceUnpack::Cause::FullRangeYuv, L"negative control: full-range YUV refused");
			h.AssertCleanLog();
		}

		// LS-IN-CAP item 1 (IN-A-05). Contract (ls-in-cap-spec.md 1): the production UnpackToTarget keeps ONE 4096-entry DV
		// full-range table per pl_gpu; SourceUnpack::RangeTableCreations() counts creations process-wide (monotonic) and
		// SourceUnpack::ResetRangeTableCacheForTest(gpu) drops that gpu's table so the next call creates it once.
		// Bars (derived, not fitted):
		//   - kFrames full-range unpacks on one gpu after a reset: creations delta == 1 (one table per pl_gpu). The base
		//     creates and uploads the table inside every call (SourceUnpackGpu.cpp UnpackToTarget: CreateDvRangeTable per
		//     call, destroyed after the dispatch), i.e. delta == kFrames; kFrames = 8 > 1 so the two cannot coincide.
		//   - limited-range DV and YUV packings never read the table: delta == 0 (DV_LIMITED_BODY has no range_tab).
		//   - every warm-cache output equals the first (cold) one AND the independent BT.2100 law, bit for bit (item 1 is a
		//     no-picture-change item: the cached table is the same table).
		// Negative control: after ResetRangeTableCacheForTest the next full-range call creates exactly once again (1, never
		// 0: the reset really drops the table) and still gives the cold output; a further call adds nothing.
		// RED on the base: RangeTableCreations / ResetRangeTableCacheForTest do not exist (and the base would count kFrames).
		TEST_METHOD(DvRangeTableIsCreatedOncePerGpuAndMatchesAColdCacheUnpack)
		{
			Harness h;
			Assert::IsTrue(h.Init(), L"Could not create the libplacebo test device");
			const int w = 128, hgt = 33;   // 4224 pixels: every 12-bit intensity code appears at least once
			SourceUnpack::Request req;
			req.packing = SourceUnpack::Packing::DvTunnel;
			req.width = w;
			req.height = hgt;
			req.rowBytes = static_cast<size_t>(w) * 4 + 8;
			req.container = VideoFrameEncoding::R10l;
			req.rgbBitAlignment = 2;
			req.fullRange = true;
			std::vector<uint8_t> raw(req.rowBytes * hgt);
			for (auto& b : raw)
				b = static_cast<uint8_t>(h.Next() >> 9);
			for (int y = 0; y < hgt; ++y)
				for (int x = 0; x < w; ++x)
				{
					const uint16_t code = static_cast<uint16_t>(static_cast<uint32_t>(y * w + x) % 4096u);
					uint8_t* p = raw.data() + req.rowBytes * y + static_cast<size_t>(x) * 4;
					PackWireDvTunnelWord(p, req.container, req.rgbBitAlignment, code, static_cast<uint16_t>(h.Next() & 0xFFFu), h.Next());
				}
			std::vector<uint16_t> law(static_cast<size_t>(w) * hgt);
			for (int y = 0; y < hgt; ++y)
				for (int x = 0; x < w; ++x)
					law[static_cast<size_t>(y) * w + x] = IndependentLuma16(req, raw, x, y);

			constexpr int kFrames = 8;
			SourceUnpack::ResetRangeTableCacheForTest(h.gpu);
			const uint64_t before = SourceUnpack::RangeTableCreations();
			std::vector<uint16_t> cold;
			for (int frame = 0; frame < kFrames; ++frame)
			{
				Assert::IsTrue(h.Unpack(req, raw.data(), nullptr), ExtendedRangeGpuProbe::ToWide(h.LastError()).c_str());
				const std::vector<uint16_t> got = h.Download();
				if (frame == 0)
				{
					cold = got;
					Assert::IsTrue(cold == law, L"the cold-cache unpack follows the BT.2100 narrow law exactly");
				}
				else
					Assert::IsTrue(got == cold, (L"warm-cache frame " + std::to_wstring(frame) + L" differs from the cold one").c_str());
			}
			const uint64_t fullDelta = SourceUnpack::RangeTableCreations() - before;
			Assert::AreEqual<uint64_t>(1, fullDelta,
				(L"one DV range table per pl_gpu over " + std::to_wstring(kFrames) + L" unpacks, got " +
					std::to_wstring(fullDelta) + L" (the base creates one per call)").c_str());

			// Limited-range DV and a YUV packing never create the table.
			SourceUnpack::Request limited = req;
			limited.fullRange = false;
			SourceUnpack::Request yuv;
			yuv.packing = SourceUnpack::Packing::Uyvy8;
			yuv.width = w;
			yuv.height = hgt;
			yuv.rowBytes = SourceUnpack::MinRowBytes(SourceUnpack::Packing::Uyvy8, w);
			std::vector<uint8_t> yuvRaw(yuv.rowBytes * hgt, 0x5Au);
			SourceUnpack::ResetRangeTableCacheForTest(h.gpu);
			const uint64_t beforeOthers = SourceUnpack::RangeTableCreations();
			for (int frame = 0; frame < 3; ++frame)
			{
				Assert::IsTrue(h.Unpack(limited, raw.data(), nullptr), ExtendedRangeGpuProbe::ToWide(h.LastError()).c_str());
				Assert::IsTrue(h.Unpack(yuv, yuvRaw.data(), nullptr), ExtendedRangeGpuProbe::ToWide(h.LastError()).c_str());
			}
			Assert::AreEqual<uint64_t>(0, SourceUnpack::RangeTableCreations() - beforeOthers,
				L"limited-range DV and YUV unpacks never create the DV range table");

			// Negative control: a cold cache creates exactly once again, with the same output.
			SourceUnpack::ResetRangeTableCacheForTest(h.gpu);
			const uint64_t beforeCold = SourceUnpack::RangeTableCreations();
			Assert::IsTrue(h.Unpack(req, raw.data(), nullptr), ExtendedRangeGpuProbe::ToWide(h.LastError()).c_str());
			Assert::AreEqual<uint64_t>(1, SourceUnpack::RangeTableCreations() - beforeCold,
				L"negative control: after ResetRangeTableCacheForTest the next full-range unpack creates the table (1, never 0)");
			Assert::IsTrue(h.Download() == cold, L"the re-created table gives the cold output");
			Assert::IsTrue(h.Unpack(req, raw.data(), nullptr), ExtendedRangeGpuProbe::ToWide(h.LastError()).c_str());
			Assert::AreEqual<uint64_t>(1, SourceUnpack::RangeTableCreations() - beforeCold, L"and the call after it reuses it");
			h.AssertCleanLog();
		}

		// W5-SEAL-FIX (M-01): full-range DV tunnel unpacked by Case (ii) Capture::FillSourcePlane produces studio-limited
		// R16 samples (DV_FULL_BODY -> FullLumaToLimited12 << 4), so SourcePlaneSet reports PL_COLOR_LEVELS_LIMITED and
		// fullRange == false (allowing SetP13Lookup GPU tap without CPU fallback).
		BEGIN_TEST_METHOD_ATTRIBUTE(DvTunnelFullRangeFillSourcePlaneReportsLimitedLevelsAndFalseFullRange)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvTunnelFullRangeFillSourcePlaneReportsLimitedLevelsAndFalseFullRange)
		{
			std::string plLog;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP D3D11 + libplacebo test device");
			fixture.CaptureLog(&plLog);

			const int w = 64, hgt = 32;
			const size_t rowBytes = SourceUnpack::MinRowBytes(SourceUnpack::Packing::DvTunnel, w);
			std::vector<uint8_t> raw(rowBytes * static_cast<size_t>(hgt), 0u);
			for (int y = 0; y < hgt; ++y)
				for (int x = 0; x < w; ++x)
				{
					const uint32_t code = static_cast<uint32_t>(y * w + x) % 4096u;
					const uint32_t word = ((code >> 4) << 10) | (code & 0xFu);   // R210 alignment 2
					uint8_t* p = raw.data() + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x) * 4u;
					p[0] = static_cast<uint8_t>((word >> 24) & 0xFFu);
					p[1] = static_cast<uint8_t>((word >> 16) & 0xFFu);
					p[2] = static_cast<uint8_t>((word >> 8) & 0xFFu);
					p[3] = static_cast<uint8_t>(word & 0xFFu);
				}

			EarlyUpload early;
			Assert::IsTrue(early.Open(fixture.Device(), fixture.Gpu(), 2), L"EarlyUpload::Open");
			EarlyUpload::SlotHandle uploaded = early.Upload(raw.data(), rowBytes, hgt);
			Assert::IsTrue(uploaded != nullptr, L"EarlyUpload::Upload");

			int host = 0;
			Vpv::Skeleton::OwnerGpuDevice ownerGpu(fixture.Gpu());
			VpSkeleton::SkeletonMemo memo;
			std::shared_ptr<Vpv::Capture::SourceRing> ring = std::make_shared<Vpv::Capture::SourceRing>();
			struct DvSlotScopeGuard
			{
				const void* hostKey;
				std::shared_ptr<Vpv::Capture::SourceRing>& ringRef;
				VpSkeleton::SkeletonMemo& memoRef;
				Vpv::Skeleton::OwnerGpuDevice& ownerRef;
				EarlyUpload& earlyRef;
				~DvSlotScopeGuard()
				{
					VpSkeleton::SourceRingFeeds::Unregister(hostKey);
					if (ringRef)
					{
						ringRef->SetWanted(false);
						ringRef->ReleaseGraveyard();
					}
					memoRef.ReleaseGpuSpots();
					ownerRef.Release();
					earlyRef.Close();
					Vpv::Capture::SourcePlanes::Forget(hostKey);
				}
			} scopeGuard{ &host, ring, memo, ownerGpu, early };

			memo.SetHost(&host);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuDevice(&ownerGpu);
			memo.SetGpuBudget(true, 16ull * 1024ull * 1024ull);
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			ring->SetWanted(true);
			VpSkeleton::QueueWindowTerms terms;
			terms.renderAhead = 1;
			terms.history = 1;
			terms.laneLead = 3;
			terms.aheadNeed = 3;
			terms.aheadNeedBy = "m01 test";
			terms.wired = VpSkeleton::QueueWindowTerms::kRenderAhead | VpSkeleton::QueueWindowTerms::kHistory
				| VpSkeleton::QueueWindowTerms::kLaneLead | VpSkeleton::QueueWindowTerms::kAheadNeed;
			const VpSkeleton::QueueWindow win = VpSkeleton::DeriveWindow(terms, 10u, memo.Epoch());
			ring->Board().Publish(win);
			memo.SetWindow(win);
			VpSkeleton::SourceRingFeeds::Register(&host, ring);

			std::shared_ptr<EarlyUploadHandoff> handoff = std::make_shared<EarlyUploadHandoff>();
			Assert::IsTrue(handoff->BeginUpload());
			handoff->Finish(std::static_pointer_cast<void>(uploaded));
			uploaded.reset();

			std::shared_ptr<Vpv::Capture::PayloadExtension> payload = std::make_shared<Vpv::Capture::PayloadExtension>();
			payload->earlyHandoff = handoff;
			payload->rawEncoding = VideoFrameEncoding::R210;
			payload->rawRowBytes = rowBytes;
			payload->earlyHeight = hgt;
			payload->earlyUploadRows = hgt;
			payload->dvTunnelRaw = true;
			payload->dvTunnelHighAligned = false;
			payload->rawFullRange = true;
			VpSkeleton::AheadFrame af;
			af.seq = 12u;
			af.width = w;
			af.height = hgt;
			af.extension = std::static_pointer_cast<void>(payload);
			ring->Update(&af, 1);
			payload.reset();
			handoff.reset();

			const VpSkeleton::AcquireResult res = memo.Acquire(VpSkeleton::kP13SourceRing, 12u, VpSkeleton::AcquireForm::Gpu);
			const std::string lastCause = memo.LastCause(VpSkeleton::kP13SourceRing);
			Assert::IsTrue(res.Ok(), (L"FillSourcePlane failed: " + std::wstring(lastCause.begin(), lastCause.end())).c_str());
			const Vpv::Capture::SourcePlaneSet* facts = Vpv::Capture::SourcePlanes::FactsOf(res);
			Assert::IsNotNull(facts);
			Assert::AreEqual(12, facts->sourceBits, L"DV tunnel unpack keeps canonical 12-bit sourceBits");
			Assert::IsTrue(facts->repr.levels == PL_COLOR_LEVELS_LIMITED,
				L"M-01: DV_FULL_BODY outputs studio-limited R16 codes so repr.levels must be PL_COLOR_LEVELS_LIMITED");
			Assert::IsFalse(facts->fullRange,
				L"M-01: DV_FULL_BODY outputs limited-range codes so fullRange must be false (accepted by SetP13Lookup)");
			AssertCleanLibplaceboLog(plLog);
		}
		// P13 Packed & Native RGB (r210, R10b, R10l, R12B, R12L, ARGB, BGRA) bit-exact WARP luma (R16) & chroma (RG16)
		// verification against independent 64-bit integer ITU-R BT.709 / BT.2020 / BT.601 studio & full-range laws,
		// including 256-byte padded stride, SMPTE 268M C.4 36-byte/8-pixel R12B endian word reversal, and neutral gray
		// zero-bias midpoint (32768 = 0x8000).
		BEGIN_TEST_METHOD_ATTRIBUTE(PackedRgb10And12BitUnpackLumaAndChromaMatchIntegerLaws)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PackedRgb10And12BitUnpackLumaAndChromaMatchIntegerLaws)
		{
			Harness h;
			Assert::IsTrue(h.Init(), L"Could not create the libplacebo test device");
			struct DispatchGuard
			{
				pl_dispatch d = nullptr;
				~DispatchGuard() { pl_dispatch_destroy(&d); }
			} dispGuard{ pl_dispatch_create(h.fixture.Log(), h.gpu) };
			pl_dispatch dispatch = dispGuard.d;
			Assert::IsNotNull(dispatch);
			pl_fmt r16 = VpvGpu::Unorm16Linear(h.gpu, 1);
			pl_fmt rg16 = VpvGpu::Unorm16Linear(h.gpu, 2);
			pl_fmt rgba8 = VpvGpu::RawRgba8Format(h.gpu);
			Assert::IsNotNull(r16);
			Assert::IsNotNull(rg16);
			Assert::IsNotNull(rgba8);

			Assert::AreEqual(10, SourceUnpack::SourceBits(SourceUnpack::Packing::Rgb10R210));
			Assert::AreEqual(10, SourceUnpack::SourceBits(SourceUnpack::Packing::Rgb10));
			Assert::AreEqual(12, SourceUnpack::SourceBits(SourceUnpack::Packing::Rgb12));
			Assert::AreEqual(8, SourceUnpack::SourceBits(SourceUnpack::Packing::Rgb8));
			Assert::AreEqual(10, SourceUnpack::PlaneColorDepth(SourceUnpack::Packing::Rgb8));

			const int w = 64, hgt = 16;
			pl_tex_params yParams = VpvGpu::MakeStorablePlaneParams(w, hgt, r16, true);
			pl_tex_params uvParams = VpvGpu::MakeStorablePlaneParams(w, hgt, rg16, true);
			struct TexPairGuard
			{
				pl_gpu gpu;
				pl_tex a = nullptr;
				pl_tex b = nullptr;
				~TexPairGuard()
				{
					if (gpu && a) pl_tex_destroy(gpu, &a);
					if (gpu && b) pl_tex_destroy(gpu, &b);
				}
			} dstPair{ h.gpu, pl_tex_create(h.gpu, &yParams), pl_tex_create(h.gpu, &uvParams) };
			pl_tex dstY = dstPair.a;
			pl_tex dstUv = dstPair.b;
			Assert::IsNotNull(dstY);
			Assert::IsNotNull(dstUv);

			auto roundDiv64 = [](int64_t num, int64_t den) -> int64_t {
				return num >= 0 ? (num + den / 2) / den : -(((-num) + den / 2) / den);
			};
			auto roundQ20 = [](int64_t v) -> int {
				const int64_t half = int64_t(1) << 19;
				return v >= 0 ? static_cast<int>((v + half) >> 20) : -static_cast<int>(((-v) + half) >> 20);
			};
			auto clampInt = [](int v, int lo, int hi) -> int {
				return v < lo ? lo : (v > hi ? hi : v);
			};

			struct RgbCase
			{
				SourceUnpack::Packing packing;
				bool bigEndian;
				bool fullRange;
				SourceUnpack::ColorMatrix matrix;
			};
			const RgbCase cases[] = {
				{ SourceUnpack::Packing::Rgb10R210, true,  false, SourceUnpack::ColorMatrix::Bt709 },
				{ SourceUnpack::Packing::Rgb10R210, true,  true,  SourceUnpack::ColorMatrix::Bt2020 },
				{ SourceUnpack::Packing::Rgb10,     true,  false, SourceUnpack::ColorMatrix::Bt709 },
				{ SourceUnpack::Packing::Rgb10,     false, false, SourceUnpack::ColorMatrix::Bt2020 },
				{ SourceUnpack::Packing::Rgb10,     false, true,  SourceUnpack::ColorMatrix::Bt601 },
				{ SourceUnpack::Packing::Rgb12,     true,  true,  SourceUnpack::ColorMatrix::Bt709 },
				{ SourceUnpack::Packing::Rgb12,     false, true,  SourceUnpack::ColorMatrix::Bt2020 },
				{ SourceUnpack::Packing::Rgb12,     true,  false, SourceUnpack::ColorMatrix::Bt601 },
				{ SourceUnpack::Packing::Rgb8,      true,  true,  SourceUnpack::ColorMatrix::Bt709 },
				{ SourceUnpack::Packing::Rgb8,      false, false, SourceUnpack::ColorMatrix::Bt2020 },
			};

			for (const RgbCase& rc : cases)
			{
				SourceUnpack::Request req;
				req.packing = rc.packing;
				req.width = w;
				req.height = hgt;
				req.rowBytes = ((SourceUnpack::MinRowBytes(rc.packing, w) + 255u) / 256u) * 256u + 16u;   // padded stride
				req.fullRange = rc.fullRange;
				req.matrix = rc.matrix;
				req.containerBigEndian = rc.bigEndian;
				req.chromaSubsampleY = 1;
				Assert::IsTrue(SourceUnpack::Validate(req) == SourceUnpack::Cause::None);
				Assert::IsTrue(SourceUnpack::ValidateChroma(req) == SourceUnpack::Cause::None);

				std::vector<uint8_t> raw(req.rowBytes * static_cast<size_t>(hgt), 0xA5u);
				std::vector<uint16_t> refY(static_cast<size_t>(w) * static_cast<size_t>(hgt), 0u);
				std::vector<uint16_t> refUv(static_cast<size_t>(w) * static_cast<size_t>(hgt) * 2u, 0u);

				for (int y = 0; y < hgt; ++y)
				{
					uint8_t* row = raw.data() + static_cast<size_t>(y) * req.rowBytes;
					for (int bx = 0; bx < w; bx += 8)
					{
						int rCh[8], gCh[8], bCh[8];
						for (int i = 0; i < 8; ++i)
						{
							const int idx = y * w + bx + i;
							const bool gray = (y == 0);   // row 0 sweeps neutral gray R == G == B
							if (rc.packing == SourceUnpack::Packing::Rgb12)
							{
								const int g12 = (idx * 67) & 4095;
								rCh[i] = gray ? g12 : ((idx * 371 + 19) & 4095);
								gCh[i] = gray ? g12 : ((idx * 997 + 2048) & 4095);
								bCh[i] = gray ? g12 : ((idx * 1613 + 4095) & 4095);
							}
							else if (rc.packing == SourceUnpack::Packing::Rgb8)
							{
								const int g8 = idx & 255;
								rCh[i] = gray ? g8 : ((idx * 37 + 7) & 255);
								gCh[i] = gray ? g8 : ((idx * 91 + 128) & 255);
								bCh[i] = gray ? g8 : ((idx * 151 + 255) & 255);
							}
							else
							{
								const int g10 = idx & 1023;
								rCh[i] = gray ? g10 : ((idx * 97 + 13) & 1023);
								gCh[i] = gray ? g10 : ((idx * 251 + 512) & 1023);
								bCh[i] = gray ? g10 : ((idx * 409 + 1023) & 1023);
							}
						}

						if (rc.packing == SourceUnpack::Packing::Rgb12)
						{
							uint8_t stream[36]{};
							for (int j = 0; j < 4; ++j)
							{
								const int r0 = rCh[2 * j], g0 = gCh[2 * j], b0 = bCh[2 * j];
								const int r1 = rCh[2 * j + 1], g1 = gCh[2 * j + 1], b1 = bCh[2 * j + 1];
								const int base = 9 * j;
								stream[base + 0] = static_cast<uint8_t>(r0 & 0xFF);
								stream[base + 1] = static_cast<uint8_t>(((r0 >> 8) & 0x0F) | ((g0 & 0x0F) << 4));
								stream[base + 2] = static_cast<uint8_t>((g0 >> 4) & 0xFF);
								stream[base + 3] = static_cast<uint8_t>(b0 & 0xFF);
								stream[base + 4] = static_cast<uint8_t>(((b0 >> 8) & 0x0F) | ((r1 & 0x0F) << 4));
								stream[base + 5] = static_cast<uint8_t>((r1 >> 4) & 0xFF);
								stream[base + 6] = static_cast<uint8_t>(g1 & 0xFF);
								stream[base + 7] = static_cast<uint8_t>(((g1 >> 8) & 0x0F) | ((b1 & 0x0F) << 4));
								stream[base + 8] = static_cast<uint8_t>((b1 >> 4) & 0xFF);
							}
							uint8_t* dstBlk = row + static_cast<size_t>(bx / 8) * 36u;
							for (int m = 0; m < 36; ++m)
								dstBlk[m] = stream[rc.bigEndian ? (m ^ 3) : m];
						}
						else
						{
							for (int i = 0; i < 8; ++i)
							{
								uint8_t* px = row + static_cast<size_t>(bx + i) * 4u;
								if (rc.packing == SourceUnpack::Packing::Rgb8)
								{
									if (rc.bigEndian)
									{
										px[0] = 0xFFu;
										px[1] = static_cast<uint8_t>(rCh[i]);
										px[2] = static_cast<uint8_t>(gCh[i]);
										px[3] = static_cast<uint8_t>(bCh[i]);
									}
									else
									{
										px[0] = static_cast<uint8_t>(bCh[i]);
										px[1] = static_cast<uint8_t>(gCh[i]);
										px[2] = static_cast<uint8_t>(rCh[i]);
										px[3] = 0xFFu;
									}
								}
								else
								{
									const uint32_t w32 = rc.packing == SourceUnpack::Packing::Rgb10R210
										? ((uint32_t(rCh[i]) << 20) | (uint32_t(gCh[i]) << 10) | uint32_t(bCh[i]))
										: ((uint32_t(rCh[i]) << 22) | (uint32_t(gCh[i]) << 12) | (uint32_t(bCh[i]) << 2) | 3u);
									const bool be = (rc.packing == SourceUnpack::Packing::Rgb10R210) || rc.bigEndian;
									px[0] = static_cast<uint8_t>(be ? (w32 >> 24) : w32);
									px[1] = static_cast<uint8_t>(be ? (w32 >> 16) : (w32 >> 8));
									px[2] = static_cast<uint8_t>(be ? (w32 >> 8) : (w32 >> 16));
									px[3] = static_cast<uint8_t>(be ? w32 : (w32 >> 24));
								}
							}
						}

						const Vpv::AnalysisDomain::FullRgbCoefficients& fc =
							rc.matrix == SourceUnpack::ColorMatrix::Bt2020 ? Vpv::AnalysisDomain::BT2020_FULL :
							(rc.matrix == SourceUnpack::ColorMatrix::Bt601 ? Vpv::AnalysisDomain::BT601_FULL :
								Vpv::AnalysisDomain::BT709_FULL);
						const int r10Mat[3][9] = {
							{ 222927, 749942, 75707, -122880, -413378, 536258, 536258, -487086, -49172 },
							{ 275461, 710935, 62181, -149755, -386503, 536258, 536258, -493128, -43130 },
							{ 313524, 615514, 119538, -180972, -355286, 536258, 536258, -449049, -87209 },
						};
						const int r210Mat[3][9] = {
							{ 217951, 733202, 74017, -120138, -404150, 524288, 524288, -476214, -48074 },
							{ 269312, 695065, 60793, -146413, -377875, 524288, 524288, -482120, -42168 },
							{ 306526, 601775, 116869, -176934, -347354, 524288, 524288, -439026, -85262 },
						};
						const int mi = rc.matrix == SourceUnpack::ColorMatrix::Bt2020 ? 1
							: (rc.matrix == SourceUnpack::ColorMatrix::Bt601 ? 2 : 0);
						const int* lim = rc.packing == SourceUnpack::Packing::Rgb10R210 ? r210Mat[mi] : r10Mat[mi];

						for (int i = 0; i < 8; ++i)
						{
							const size_t at = static_cast<size_t>(y * w + bx + i);
							if (rc.packing == SourceUnpack::Packing::Rgb12)
							{
								int y12 = 0, cb12 = 0, cr12 = 0;
								if (rc.fullRange)
								{
									int64_t ys = int64_t(fc.yR) * rCh[i] + int64_t(fc.yG) * gCh[i] + int64_t(fc.yB) * bCh[i];
									if (ys > 4095LL * 65536LL) ys = 4095LL * 65536LL;
									const int64_t cbs = int64_t(fc.cbR) * rCh[i] + int64_t(fc.cbG) * gCh[i] + int64_t(fc.cbB) * bCh[i];
									const int64_t crs = int64_t(fc.crR) * rCh[i] + int64_t(fc.crG) * gCh[i] + int64_t(fc.crB) * bCh[i];
									y12 = clampInt(256 + static_cast<int>(roundDiv64(ys * 3504LL, 4095LL * 65536LL)), 0, 4095);
									cb12 = clampInt(2048 + static_cast<int>(roundDiv64(cbs * 3584LL, 4095LL * 65536LL)), 0, 4095);
									cr12 = clampInt(2048 + static_cast<int>(roundDiv64(crs * 3584LL, 4095LL * 65536LL)), 0, 4095);
								}
								else
								{
									const int64_t ox = rCh[i] - 256, oy = gCh[i] - 256, oz = bCh[i] - 256;
									y12 = clampInt(256 + roundQ20(lim[0] * ox + lim[1] * oy + lim[2] * oz), 0, 4095);
									cb12 = clampInt(2048 + roundQ20(lim[3] * ox + lim[4] * oy + lim[5] * oz), 0, 4095);
									cr12 = clampInt(2048 + roundQ20(lim[6] * ox + lim[7] * oy + lim[8] * oz), 0, 4095);
								}
								refY[at] = static_cast<uint16_t>(y12 << 4);
								refUv[at * 2u + 0u] = static_cast<uint16_t>(cb12 << 4);
								refUv[at * 2u + 1u] = static_cast<uint16_t>(cr12 << 4);
							}
							else
							{
								int r10 = rCh[i], g10 = gCh[i], b10 = bCh[i];
								if (rc.packing == SourceUnpack::Packing::Rgb8)
								{
									r10 = rc.fullRange ? ((r10 * 1023 + 127) / 255) : (r10 << 2);
									g10 = rc.fullRange ? ((g10 * 1023 + 127) / 255) : (g10 << 2);
									b10 = rc.fullRange ? ((b10 * 1023 + 127) / 255) : (b10 << 2);
								}
								int y10 = 0, cb10 = 0, cr10 = 0;
								if (rc.fullRange)
								{
									const int64_t ys = int64_t(fc.yR) * r10 + int64_t(fc.yG) * g10 + int64_t(fc.yB) * b10;
									const int64_t cbs = int64_t(fc.cbR) * r10 + int64_t(fc.cbG) * g10 + int64_t(fc.cbB) * b10;
									const int64_t crs = int64_t(fc.crR) * r10 + int64_t(fc.crG) * g10 + int64_t(fc.crB) * b10;
									y10 = Vpv::AnalysisDomain::FullLumaToLimited(ys, 65536);
									cb10 = Vpv::AnalysisDomain::FullChromaToLimited(cbs, 65536);
									cr10 = Vpv::AnalysisDomain::FullChromaToLimited(crs, 65536);
								}
								else
								{
									const int64_t ox = r10 - 64, oy = g10 - 64, oz = b10 - 64;
									y10 = clampInt(64 + roundQ20(lim[0] * ox + lim[1] * oy + lim[2] * oz), 0, 1023);
									cb10 = clampInt(512 + roundQ20(lim[3] * ox + lim[4] * oy + lim[5] * oz), 0, 1023);
									cr10 = clampInt(512 + roundQ20(lim[6] * ox + lim[7] * oy + lim[8] * oz), 0, 1023);
								}
								refY[at] = static_cast<uint16_t>(y10 << 6);
								refUv[at * 2u + 0u] = static_cast<uint16_t>(cb10 << 6);
								refUv[at * 2u + 1u] = static_cast<uint16_t>(cr10 << 6);
							}
							if (y == 0)
							{
								Assert::AreEqual<uint16_t>(32768u, refUv[at * 2u + 0u], L"neutral gray Cb == 32768");
								Assert::AreEqual<uint16_t>(32768u, refUv[at * 2u + 1u], L"neutral gray Cr == 32768");
							}
						}
					}
				}

				SourceUnpack::Cause cause = SourceUnpack::Cause::Count;
				std::string err;
				Assert::IsTrue(SourceUnpack::UnpackToTarget(h.gpu, dispatch, req, raw.data(), nullptr, dstY, &cause, &err),
					ExtendedRangeGpuProbe::ToWide(err).c_str());
				Assert::IsTrue(SourceUnpack::UnpackChromaToTarget(h.gpu, dispatch, req, raw.data(), nullptr, dstUv, &cause, &err),
					ExtendedRangeGpuProbe::ToWide(err).c_str());

				std::vector<uint16_t> gotY(refY.size(), 0u);
				std::vector<uint16_t> gotUv(refUv.size(), 0u);
				pl_tex_transfer_params dlY{};
				dlY.tex = dstY;
				dlY.ptr = gotY.data();
				Assert::IsTrue(pl_tex_download(h.gpu, &dlY));
				pl_tex_transfer_params dlUv{};
				dlUv.tex = dstUv;
				dlUv.ptr = gotUv.data();
				Assert::IsTrue(pl_tex_download(h.gpu, &dlUv));
				Assert::AreEqual(0, std::memcmp(refY.data(), gotY.data(), refY.size() * sizeof(uint16_t)),
					L"RGB luma UnpackToTarget matches 64-bit integer studio-limited law bit-for-bit");
				Assert::AreEqual(0, std::memcmp(refUv.data(), gotUv.data(), refUv.size() * sizeof(uint16_t)),
					L"RGB chroma UnpackChromaToTarget matches 64-bit integer studio-limited law bit-for-bit");

				const pl_tex_params rawParams = VpvGpu::MakeRawUploadParams(static_cast<int>(req.rowBytes / 4u), hgt, rgba8);
				struct SingleTexGuard
				{
					pl_gpu gpu;
					pl_tex tex = nullptr;
					~SingleTexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				} uploadedGuard{ h.gpu, pl_tex_create(h.gpu, &rawParams) };
				Assert::IsNotNull(uploadedGuard.tex);
				pl_tex_transfer_params up{};
				up.tex = uploadedGuard.tex;
				up.ptr = raw.data();
				up.row_pitch = req.rowBytes;
				Assert::IsTrue(pl_tex_upload(h.gpu, &up));
				Assert::IsTrue(SourceUnpack::UnpackToTarget(h.gpu, dispatch, req, nullptr, uploadedGuard.tex, dstY, &cause, &err),
					ExtendedRangeGpuProbe::ToWide(err).c_str());
				Assert::IsTrue(SourceUnpack::UnpackChromaToTarget(h.gpu, dispatch, req, nullptr, uploadedGuard.tex, dstUv, &cause, &err),
					ExtendedRangeGpuProbe::ToWide(err).c_str());
				std::fill(gotY.begin(), gotY.end(), uint16_t(0));
				std::fill(gotUv.begin(), gotUv.end(), uint16_t(0));
				Assert::IsTrue(pl_tex_download(h.gpu, &dlY));
				Assert::IsTrue(pl_tex_download(h.gpu, &dlUv));
				Assert::AreEqual(0, std::memcmp(refY.data(), gotY.data(), refY.size() * sizeof(uint16_t)),
					L"RGB luma (nullptr, uploadedTex) route matches 64-bit integer studio-limited law bit-for-bit");
				Assert::AreEqual(0, std::memcmp(refUv.data(), gotUv.data(), refUv.size() * sizeof(uint16_t)),
					L"RGB chroma (nullptr, uploadedTex) route matches 64-bit integer studio-limited law bit-for-bit");
			}

			SourceUnpack::Request badR12;
			badR12.packing = SourceUnpack::Packing::Rgb12;
			badR12.width = 62;
			badR12.height = 16;
			badR12.rowBytes = 512;
			Assert::IsTrue(SourceUnpack::Validate(badR12) == SourceUnpack::Cause::BadGeometry);
			h.AssertCleanLog();
		}

		// Demand-gated RG16 YUV chroma unpack (P010, P210, NV12, P016, V210, UYVY) bit-exact WARP verification +
		// negative controls: DV tunnel chroma refusal (Cause::DvChromaUnsupported) and two-plane short-upload guard.
		BEGIN_TEST_METHOD_ATTRIBUTE(QueuedChromaUnpackRg16MatchesFormatBitsAndRefusesDvTunnel)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(QueuedChromaUnpackRg16MatchesFormatBitsAndRefusesDvTunnel)
		{
			Harness h;
			Assert::IsTrue(h.Init(), L"Could not create the libplacebo test device");
			struct DispatchGuard
			{
				pl_dispatch d = nullptr;
				~DispatchGuard() { pl_dispatch_destroy(&d); }
			} dispGuard{ pl_dispatch_create(h.fixture.Log(), h.gpu) };
			pl_dispatch dispatch = dispGuard.d;
			Assert::IsNotNull(dispatch);
			pl_fmt rg16 = VpvGpu::Unorm16Linear(h.gpu, 2);
			pl_fmt rgba8 = VpvGpu::RawRgba8Format(h.gpu);
			Assert::IsNotNull(rg16);
			Assert::IsNotNull(rgba8);

			struct YuvChromaCase
			{
				SourceUnpack::Packing packing;
				int subY;
			};
			const YuvChromaCase cases[] = {
				{ SourceUnpack::Packing::Planar16,     2 },   // P010 4:2:0
				{ SourceUnpack::Packing::Planar16,     1 },   // P210 4:2:2
				{ SourceUnpack::Packing::Planar8,      2 },   // NV12 4:2:0
				{ SourceUnpack::Packing::Planar16P016, 2 },   // P016 4:2:0 (12-bit MSB)
				{ SourceUnpack::Packing::V210,         1 },   // V210 4:2:2
				{ SourceUnpack::Packing::Uyvy8,        1 },   // UYVY / HDYC 4:2:2
			};

			const int w = 66, hgt = 20;   // non-multiple-of-4 width (33 chroma columns) exercises V210 partial group & padded stride
			for (const YuvChromaCase& yc : cases)
			{
				SourceUnpack::Request req;
				req.packing = yc.packing;
				req.width = w;
				req.height = hgt;
				req.chromaSubsampleY = yc.subY;
				req.rowBytes = ((SourceUnpack::MinRowBytes(yc.packing, w) + 3u) & ~size_t(3u)) + 12u;
				Assert::IsTrue(SourceUnpack::ValidateChroma(req) == SourceUnpack::Cause::None);

				const int cW = SourceUnpack::ChromaWidth(req);
				const int cH = SourceUnpack::ChromaHeight(req);
				const int rawRows = SourceUnpack::RequiredRawRows(req, true);
				std::vector<uint8_t> raw(req.rowBytes * static_cast<size_t>(rawRows), 0u);
				for (size_t i = 0; i < raw.size(); ++i)
					raw[i] = static_cast<uint8_t>(h.Next() >> 9);

				std::vector<uint16_t> refUv(static_cast<size_t>(cW) * static_cast<size_t>(cH) * 2u, 0u);
				for (int cy = 0; cy < cH; ++cy)
				{
					for (int cx = 0; cx < cW; ++cx)
					{
						uint16_t cb16 = 0, cr16 = 0;
						if (yc.packing == SourceUnpack::Packing::Planar16 || yc.packing == SourceUnpack::Packing::Planar16P016)
						{
							const uint8_t* p = raw.data() + static_cast<size_t>(hgt + cy) * req.rowBytes + static_cast<size_t>(cx) * 4u;
							const uint16_t uWord = static_cast<uint16_t>(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
							const uint16_t vWord = static_cast<uint16_t>(uint16_t(p[2]) | (uint16_t(p[3]) << 8));
							const uint16_t mask = yc.packing == SourceUnpack::Packing::Planar16P016 ? 0xFFF0u : 0xFFC0u;
							cb16 = uWord & mask;
							cr16 = vWord & mask;
						}
						else if (yc.packing == SourceUnpack::Packing::Planar8)
						{
							const uint8_t* p = raw.data() + static_cast<size_t>(hgt + cy) * req.rowBytes + static_cast<size_t>(cx) * 2u;
							cb16 = static_cast<uint16_t>(uint16_t(p[0]) << 8);
							cr16 = static_cast<uint16_t>(uint16_t(p[1]) << 8);
						}
						else if (yc.packing == SourceUnpack::Packing::Uyvy8)
						{
							const uint8_t* p = raw.data() + static_cast<size_t>(cy) * req.rowBytes + static_cast<size_t>(cx) * 4u;
							cb16 = static_cast<uint16_t>(uint16_t(p[0]) << 8);
							cr16 = static_cast<uint16_t>(uint16_t(p[2]) << 8);
						}
						else
						{
							const int grp = cx / 3, ph = cx % 3;
							const uint8_t* gPtr = raw.data() + static_cast<size_t>(cy) * req.rowBytes + static_cast<size_t>(grp) * 16u;
							auto rd32 = [gPtr](int wi) -> uint32_t {
								const uint8_t* q = gPtr + wi * 4;
								return uint32_t(q[0]) | (uint32_t(q[1]) << 8) | (uint32_t(q[2]) << 16) | (uint32_t(q[3]) << 24);
							};
							const uint32_t cb10 = ph == 0 ? (rd32(0) & 1023u) : (ph == 1 ? ((rd32(1) >> 10) & 1023u) : ((rd32(2) >> 20) & 1023u));
							const uint32_t cr10 = ph == 0 ? ((rd32(0) >> 20) & 1023u) : (ph == 1 ? (rd32(2) & 1023u) : ((rd32(3) >> 10) & 1023u));
							cb16 = static_cast<uint16_t>(cb10 << 6);
							cr16 = static_cast<uint16_t>(cr10 << 6);
						}
						const size_t at = (static_cast<size_t>(cy) * static_cast<size_t>(cW) + static_cast<size_t>(cx)) * 2u;
						refUv[at + 0u] = cb16;
						refUv[at + 1u] = cr16;
					}
				}

				pl_tex_params uvParams = VpvGpu::MakeStorablePlaneParams(cW, cH, rg16, true);
				struct SingleTexGuard
				{
					pl_gpu gpu;
					pl_tex tex = nullptr;
					~SingleTexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				} dstUvGuard{ h.gpu, pl_tex_create(h.gpu, &uvParams) };
				pl_tex dstUv = dstUvGuard.tex;
				Assert::IsNotNull(dstUv);
				SourceUnpack::Cause cause = SourceUnpack::Cause::Count;
				std::string err;
				Assert::IsTrue(SourceUnpack::UnpackChromaToTarget(h.gpu, dispatch, req, raw.data(), nullptr, dstUv, &cause, &err),
					ExtendedRangeGpuProbe::ToWide(err).c_str());
				std::vector<uint16_t> gotUv(refUv.size(), 0u);
				pl_tex_transfer_params dl{};
				dl.tex = dstUv;
				dl.ptr = gotUv.data();
				Assert::IsTrue(pl_tex_download(h.gpu, &dl));
				Assert::AreEqual(0, std::memcmp(refUv.data(), gotUv.data(), refUv.size() * sizeof(uint16_t)),
					L"UnpackChromaToTarget (host route) matches independent format decode bit-for-bit");

				const pl_tex_params fullRawParams = VpvGpu::MakeRawUploadParams(static_cast<int>(req.rowBytes / 4u), rawRows, rgba8);
				SingleTexGuard uploadedGuard{ h.gpu, pl_tex_create(h.gpu, &fullRawParams) };
				Assert::IsNotNull(uploadedGuard.tex);
				pl_tex_transfer_params up{};
				up.tex = uploadedGuard.tex;
				up.ptr = raw.data();
				up.row_pitch = req.rowBytes;
				Assert::IsTrue(pl_tex_upload(h.gpu, &up));
				Assert::IsTrue(SourceUnpack::UnpackChromaToTarget(h.gpu, dispatch, req, nullptr, uploadedGuard.tex, dstUv, &cause, &err),
					ExtendedRangeGpuProbe::ToWide(err).c_str());
				std::fill(gotUv.begin(), gotUv.end(), uint16_t(0));
				Assert::IsTrue(pl_tex_download(h.gpu, &dl));
				Assert::AreEqual(0, std::memcmp(refUv.data(), gotUv.data(), refUv.size() * sizeof(uint16_t)),
					L"UnpackChromaToTarget (nullptr, uploadedTex) route matches independent format decode bit-for-bit");
			}

			SourceUnpack::Request dvReq;
			dvReq.packing = SourceUnpack::Packing::DvTunnel;
			dvReq.container = VideoFrameEncoding::R210;
			dvReq.rgbBitAlignment = 1;
			dvReq.width = 64;
			dvReq.height = 16;
			dvReq.rowBytes = 256;
			Assert::IsTrue(SourceUnpack::Validate(dvReq) == SourceUnpack::Cause::None);
			Assert::IsTrue(SourceUnpack::ValidateChroma(dvReq) == SourceUnpack::Cause::DvChromaUnsupported);
			Assert::AreEqual(std::string("dv tunnel chroma uses reshaped IPT"),
				std::string(SourceUnpack::CauseName(SourceUnpack::Cause::DvChromaUnsupported)));

			SourceUnpack::Request p010Req;
			p010Req.packing = SourceUnpack::Packing::Planar16;
			p010Req.width = 64;
			p010Req.height = 16;
			p010Req.chromaSubsampleY = 2;
			p010Req.rowBytes = 128;
			const pl_tex_params shortRawParams = VpvGpu::MakeRawUploadParams(32, 16, rgba8);
			pl_tex_params uv32x8Params = VpvGpu::MakeStorablePlaneParams(32, 8, rg16, true);
			struct ShortPairGuard
			{
				pl_gpu gpu;
				pl_tex a = nullptr;
				pl_tex b = nullptr;
				~ShortPairGuard()
				{
					if (gpu && a) pl_tex_destroy(gpu, &a);
					if (gpu && b) pl_tex_destroy(gpu, &b);
				}
			} shortPair{ h.gpu, pl_tex_create(h.gpu, &shortRawParams), pl_tex_create(h.gpu, &uv32x8Params) };
			Assert::IsNotNull(shortPair.a);
			Assert::IsNotNull(shortPair.b);
			SourceUnpack::Cause shortCause = SourceUnpack::Cause::None;
			std::string shortErr;
			Assert::IsFalse(SourceUnpack::UnpackChromaToTarget(h.gpu, dispatch, p010Req, nullptr, shortPair.a, shortPair.b, &shortCause, &shortErr));
			Assert::IsTrue(shortCause == SourceUnpack::Cause::UploadedSizeDiffers);
			h.AssertCleanLog();
		}
	};
}
