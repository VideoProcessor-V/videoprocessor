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
		struct Harness
		{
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
				gpu = fixture.Gpu();
				dispatch = pl_dispatch_create(fixture.Log(), gpu);
				return dispatch != nullptr;
			}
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
				pl_tex early = pl_tex_create(gpu, &rp);
				Assert::IsNotNull(early);
				pl_tex_transfer_params up{};
				up.tex = early;
				up.ptr = const_cast<uint8_t*>(raw.data());
				up.row_pitch = request.rowBytes;
				Assert::IsTrue(pl_tex_upload(gpu, &up));
				Assert::IsTrue(Unpack(request, nullptr, early),
					(L"early route: " + ExtendedRangeGpuProbe::ToWide(LastError())).c_str());
				check(Download(), L"early route");
				pl_tex_destroy(gpu, &early);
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
		}

		// One 8K case (v210: the most involved field mapping; 7680 is a whole number of six-pixel groups).
		TEST_METHOD(V210MatchesTheCpuLumaDecodeAt8K)
		{
			Harness h;
			Assert::IsTrue(h.Init(), L"Could not create the libplacebo test device");
			RunYuvCase(h, VideoFrameEncoding::V210, AnalysisLumaFormat::NativeYuv422, SourceUnpack::Packing::V210, 7680, 4320, 0);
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
					pl_tex badUploaded = pl_tex_create(h.gpu, &tp);
					Assert::IsNotNull(badUploaded);
					const bool ok = h.Unpack(validReq, nullptr, badUploaded);
					pl_tex_destroy(h.gpu, &badUploaded);
					Assert::IsFalse(ok, L"mismatched uploaded texture dimensions must fail UnpackToTarget");
					Assert::IsTrue(h.LastCause() == Cause::UploadedSizeDiffers);
					Assert::IsFalse(h.LastError().empty());
				}
			}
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
			pl_dispatch dispatch = pl_dispatch_create(h.fixture.Log(), h.gpu);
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
			pl_tex callerDst = pl_tex_create(h.gpu, &dstParams);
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
				pl_tex early = pl_tex_create(h.gpu, &rp);
				Assert::IsNotNull(early);
				pl_tex_transfer_params up{};
				up.tex = early;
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
				Assert::IsTrue(SourceUnpack::UnpackToTarget(h.gpu, dispatch, req, nullptr, early, callerDst, &cause, &err));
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

				pl_tex_destroy(h.gpu, &early);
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
			pl_tex nonStorableDst = pl_tex_create(h.gpu, &nonStorableParams);
			Assert::IsNotNull(nonStorableDst);
			SourceUnpack::Cause badCause = SourceUnpack::Cause::None;
			std::string badErr;
			Assert::IsFalse(SourceUnpack::UnpackToTarget(h.gpu, dispatch, validReq, rawBytes.data(), nullptr, nonStorableDst, &badCause, &badErr));
			Assert::IsTrue(badCause == SourceUnpack::Cause::OutputCreateFailed, L"negative control: non-storable target refused");
			Assert::IsFalse(badErr.empty());
			pl_tex_destroy(h.gpu, &nonStorableDst);

			// (2) Wrong-size target texture -> Cause::OutputCreateFailed.
			pl_tex_params wrongSizeParams = dstParams;
			wrongSizeParams.w = w - 2;
			pl_tex wrongSizeDst = pl_tex_create(h.gpu, &wrongSizeParams);
			Assert::IsNotNull(wrongSizeDst);
			badCause = SourceUnpack::Cause::None;
			Assert::IsFalse(SourceUnpack::UnpackToTarget(h.gpu, dispatch, validReq, rawBytes.data(), nullptr, wrongSizeDst, &badCause, &badErr));
			Assert::IsTrue(badCause == SourceUnpack::Cause::OutputCreateFailed, L"negative control: mismatched target dimensions refused");
			pl_tex_destroy(h.gpu, &wrongSizeDst);

			// (3) Full-range YUV -> Cause::FullRangeYuv.
			SourceUnpack::Request fullYuvReq = validReq;
			fullYuvReq.fullRange = true;
			badCause = SourceUnpack::Cause::None;
			Assert::IsFalse(SourceUnpack::UnpackToTarget(h.gpu, dispatch, fullYuvReq, rawBytes.data(), nullptr, callerDst, &badCause, &badErr));
			Assert::IsTrue(badCause == SourceUnpack::Cause::FullRangeYuv, L"negative control: full-range YUV refused");

			pl_tex_destroy(h.gpu, &callerDst);
			pl_dispatch_destroy(&dispatch);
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
		}

		// W5-SEAL-FIX (M-01): full-range DV tunnel unpacked by Case (ii) Capture::FillSourcePlane produces studio-limited
		// R16 samples (DV_FULL_BODY -> FullLumaToLimited12 << 4), so SourcePlaneSet reports PL_COLOR_LEVELS_LIMITED and
		// fullRange == false (allowing SetP13Lookup GPU tap without CPU fallback).
		BEGIN_TEST_METHOD_ATTRIBUTE(DvTunnelFullRangeFillSourcePlaneReportsLimitedLevelsAndFalseFullRange)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvTunnelFullRangeFillSourcePlaneReportsLimitedLevelsAndFalseFullRange)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP D3D11 + libplacebo test device");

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
			memo.SetHost(&host);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuDevice(&ownerGpu);
			memo.SetGpuBudget(true, 16ull * 1024ull * 1024ull);
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			std::shared_ptr<Vpv::Capture::SourceRing> ring = std::make_shared<Vpv::Capture::SourceRing>();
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
			payload->dvTunnelRaw = true;
			payload->dvTunnelHighAligned = false;   // alignment 2
			payload->rawFullRange = true;           // full-range DV tunnel input -> DV_FULL_BODY outputs studio-limited R16
			VpSkeleton::AheadFrame af;
			af.seq = 12u;
			af.width = w;
			af.height = hgt;
			af.extension = std::static_pointer_cast<void>(payload);
			ring->Update(&af, 1);
			payload.reset();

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

			VpSkeleton::SourceRingFeeds::Unregister(&host);
			ring->SetWanted(false);
			ring->ReleaseGraveyard();
			memo.ReleaseGpuSpots();
			ownerGpu.Release();
			early.Close();
			Vpv::Capture::SourcePlanes::Forget(&host);
		}
	};
}
