/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// WP-14 / audit M-1 (2026-10-25): VP's DM additions as an IDolbyVisionMetadataExtension
// (DvTunnelMetadataExtension.h) instead of inline code in Bill's formatter. The extension alone:
// L9 / L10 consumed (other levels left to the formatter), the hold at the measured rate, static
// metadata for shown pictures past the hold, the transport-damage cap, an unsupported body cleared
// once the hold expires, everything off with the fixes switch off, and the base interface being a
// no-op (no extension = the formatter's own behaviour). The formatter end to end (through the hook)
// stays covered by DvSignalL8HoldTests::FormatterParsesL8AndL10AndHoldsThenStatics once
// m2-dv-formatter-hook.patch is applied.
#include "pch.h"
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include "CppUnitTest.h"

#include <VP-V/modules/input/signal/DvTunnelMetadataExtension.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelUnpackReference.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionTunnelFormatter.h>
#include <VP-V/modules/input/signal/dv_loopback/DvLoopbackHarness.h>
#include <VideoState.h>

#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace DvExtension
	{
		inline VpvDolbyVisionMetadata Dm()
		{
			VpvDolbyVisionMetadata md;
			md.valid = true;
			md.hasSceneMetadata = true;
			md.sceneMaxPq = 3000;
			md.trimCount = 1;
			md.trims[0].level = 2;
			md.trims[0].targetMaxPq = 2081;
			return md;
		}

		inline IDolbyVisionMetadataExtension::Picture Rejected(uint64_t counter, bool bodyUnsupported = false, bool fixes = true)
		{
			IDolbyVisionMetadataExtension::Picture p;
			p.fixesOn = fixes;
			p.tunnelConfirmed = true;
			p.acceptedMetadata = false;
			p.haveMetadata = true;
			p.bodyUnsupported = bodyUnsupported;
			p.counter = counter;
			return p;
		}

		inline IDolbyVisionMetadataExtension::Picture Accepted(uint64_t counter)
		{
			IDolbyVisionMetadataExtension::Picture p = Rejected(counter);
			p.acceptedMetadata = true;
			return p;
		}

		inline VpvDolbyVisionMetadata Shown(const DvTunnelMetadataExtension& e, bool reused, bool validHeader = true)
		{
			VpvDolbyVisionMetadata md = Dm();
			md.reusedPreviousDm = reused;
			e.Decorate(md, validHeader);
			return md;
		}
	}

	TEST_CLASS(DvTunnelMetadataExtensionTests)
	{
	public:
		TEST_METHOD(ConsumesL9AndL10OnlyAndTheBaseInterfaceDoesNothing)
		{
			DvTunnelMetadataExtension e;
			VpvDolbyVisionMetadata md;
			const uint8_t l9[1] = { 2 };
			Assert::IsTrue(e.ParseExtensionBlock(9, l9, 1, md));
			Assert::IsTrue(md.hasL9 && md.l9SourcePrimaryIndex == 2);
			const uint8_t odd[3] = { 1, 2, 3 };
			Assert::IsTrue(e.ParseExtensionBlock(10, odd, 3, md), L"L10 is the extension's level even when the block is bad");
			Assert::AreEqual<int>(0, md.targetDisplayCount);
			Assert::IsFalse(e.ParseExtensionBlock(6, l9, 1, md), L"other levels stay the formatter's");
			Assert::IsFalse(e.ParseExtensionBlock(254, l9, 1, md));

			IDolbyVisionMetadataExtension none;   // the defaults: the formatter's own behaviour
			VpvDolbyVisionMetadata untouched = DvExtension::Dm();
			untouched.reusedPreviousDm = true;
			Assert::IsFalse(none.ParseExtensionBlock(10, odd, 3, untouched));
			Assert::IsFalse(none.KeepDmPastLossLimit(true, true, true));
			Assert::IsFalse(none.OnPicture(DvExtension::Rejected(1)));
			none.Decorate(untouched, true);
			Assert::AreEqual<int>(0, untouched.dmHoldPhase);
			Assert::IsTrue(untouched.hasSceneMetadata && untouched.trimCount == 1);
		}

		TEST_METHOD(HoldsThenStaticsThenCapsTransportDamage)
		{
			using namespace DvExtension;
			DvTunnelMetadataExtension e;
			e.OnSignal(24000.0 / 1001.0, 2.0);   // 6 held, cap 48 (as the formatter test)
			Assert::AreEqual(6u, e.Hold().HoldPictures());
			Assert::AreEqual(48u, e.Hold().StaticCapPictures());
			Assert::IsTrue(e.KeepDmPastLossLimit(true, true, true));
			Assert::IsFalse(e.KeepDmPastLossLimit(false, true, true), L"fixes off: the old clearing");
			Assert::IsFalse(e.KeepDmPastLossLimit(true, false, true), L"no valid header: cleared");
			uint64_t c = 0;
			for (int k = 0; k < 3; ++k)
				Assert::IsFalse(e.OnPicture(Accepted(++c)));
			Assert::AreEqual<int>(0, Shown(e, false).dmHoldPhase);
			for (int k = 1; k <= 6; ++k)
			{
				Assert::IsFalse(e.OnPicture(Rejected(++c)));
				const VpvDolbyVisionMetadata md = Shown(e, true);
				Assert::IsTrue(md.dmHoldPhase == 1 && md.hasSceneMetadata && md.trimCount == 1, L"held whole");
			}
			Assert::IsFalse(e.OnPicture(Rejected(++c)));
			VpvDolbyVisionMetadata md = Shown(e, true);
			Assert::IsTrue(md.dmHoldPhase == 2 && !md.hasSceneMetadata && md.trimCount == 0, L"static for a shown picture");
			Assert::AreEqual(7u, md.dmRejectedPictures);
			md = Shown(e, true, false);
			Assert::IsTrue(md.dmHoldPhase == 2 && md.hasSceneMetadata, L"no valid header: not stripped (the picture is black)");
			for (int span = 8; span <= 48; ++span)
				Assert::IsFalse(e.OnPicture(Rejected(++c)), L"static up to the cap");
			Assert::IsTrue(e.OnPicture(Rejected(++c)), L"past the cap: cleared");
			Assert::IsFalse(e.OnPicture(Accepted(++c)));
			Assert::AreEqual<int>(0, Shown(e, false).dmHoldPhase, L"fresh DM: own again");
		}

		TEST_METHOD(UnsupportedBodyIsClearedOnceTheHoldExpires)
		{
			using namespace DvExtension;
			DvTunnelMetadataExtension e;
			e.OnSignal(24000.0 / 1001.0, 2.0);
			uint64_t c = 0;
			Assert::IsFalse(e.OnPicture(Accepted(++c)));
			for (int k = 1; k <= 6; ++k)
				Assert::IsFalse(e.OnPicture(Rejected(++c, true)), L"held briefly");
			Assert::IsTrue(e.OnPicture(Rejected(++c, true)), L"unsupported past the hold: cleared, never the old matrices");
		}

		TEST_METHOD(FixesOffLeavesEverythingAlone)
		{
			using namespace DvExtension;
			DvTunnelMetadataExtension e;
			e.OnSignal(24000.0 / 1001.0, 2.0);
			uint64_t c = 0;
			for (int k = 0; k < 100; ++k)
				Assert::IsFalse(e.OnPicture(Rejected(++c, k % 2 == 0, false)));
			const VpvDolbyVisionMetadata md = Shown(e, true);
			Assert::IsTrue(md.dmHoldPhase == 0 && md.hasSceneMetadata && md.dmRejectedPictures == 0);
		}

		// AUD02-G18: VpvDolbyVisionTunnelFormatter::BeginTitle() -> DvTunnelMetadataExtension::OnBeginTitle()
		// and UnpackPicture(..., acceptR10Override = true) vs false negative control.
		BEGIN_TEST_METHOD_ATTRIBUTE(FormatterBeginTitleResetsExtensionHoldAndUnpackPictureR10Override)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FormatterBeginTitleResetsExtensionHoldAndUnpackPictureR10Override)
		{
			// Part A: Title 1 corrupt-DM -> Phase::Static -> SDR exit -> Title 2 BeginTitle() resets hold.
			{
				constexpr uint32_t kW = 1920u, kH = 1080u;
				const size_t rowBytes = ((kW + 63u) / 64u) * 256u;

				VideoStateComPtr st = new VideoState();
				st->valid = true;
				st->displayMode = std::make_shared<DisplayMode>(kW, kH, false, 24000u, 1001u);
				st->videoFrameEncoding = VideoFrameEncoding::R210;
				st->dolbyVisionTunnel = true;

				auto ext = std::make_shared<DvTunnelMetadataExtension>();
				VpvDolbyVisionTunnelFormatter fmt;
				fmt.SetMetadataExtension(ext);
				fmt.OnVideoState(st);

				DvLoopback::IptPicture pic;
				pic.Resize(kW, kH);
				for (uint32_t y = 0; y < kH; ++y)
					for (uint32_t x = 0; x < kW; ++x)
					{
						const size_t p = static_cast<size_t>(y) * kW + x;
						pic.i[p] = static_cast<uint16_t>(300 + (x * 7 + y * 3) % 3000);
						pic.Chroma(p) = static_cast<uint16_t>(1500 + (x + 2 * y) % 1100);
					}

				DvLoopback::DmFields dm = DvLoopback::DmFields::Ipt();
				dm.sourceMinPq = 62;
				dm.sourceMaxPq = 3079;
				dm.ext.push_back(DvLoopback::Ext::L1(0, 3079, 1200));
				dm.ext.push_back(DvLoopback::Ext::L2(2081, 2300, 2048, 2048, 2048, 2048, 0));
				const uint8_t sat[6] = { 140, 128, 128, 128, 128, 128 };
				const uint8_t hue[6] = { 128, 128, 120, 128, 128, 128 };
				dm.ext.push_back(DvLoopback::Ext::L8(1, 2200, 2048, 2048, 2048, 2048, 0, 3, 2100, 2000, sat, hue));
				dm.ext.push_back(DvLoopback::Ext::L8(9, 2100, 2048, 2048, 2048, 2048, 0));
				dm.ext.push_back(DvLoopback::Ext::Raw(9, { 2 }));
				DvLoopback::PacketHeader hdr;
				hdr.currentId = hdr.affectedId = 0;

				std::vector<uint8_t> rgb;
				Assert::IsTrue(DvLoopback::BuildTunnelRgb8(pic, dm, hdr, rgb, nullptr));
				DvLoopback::ContainerOptions opts;
				opts.encoding = VideoFrameEncoding::R210;
				opts.high8 = false;
				opts.rowBytes = rowBytes;
				std::vector<uint8_t> goodBytes;
				DvLoopback::WrapRgb8(rgb, kW, kH, opts, goodBytes);

				// Corrupt continuation packet in all 3 copies -> CRC-valid header, rejected DM body.
				std::vector<uint8_t> damaged = goodBytes;
				auto at = [&](size_t pixel) { return (pixel / kW) * rowBytes + (pixel % kW) * 4u; };
				for (size_t p = 3072u; p < 2u * 3072u; ++p)
					std::copy(goodBytes.begin() + at(p + 500u * kW), goodBytes.begin() + at(p + 500u * kW) + 4u,
						damaged.begin() + at(p));

				// Plain 10-bit SDR frame (non-zero non-tunnel pattern) to trigger SDR exit and BeginTitle().
				std::vector<uint8_t> sdrBytes(rowBytes * kH, 0u);
				for (uint32_t y = 0; y < kH; ++y)
					for (uint32_t x = 0; x < kW; ++x)
					{
						const uint32_t c = 513u + ((x + y) & 0x3Fu);
						const uint32_t w = (c << 20) | ((c + 1u) << 10) | (c + 2u);
						uint8_t* p = sdrBytes.data() + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x) * 4u;
						p[0] = static_cast<uint8_t>((w >> 24) & 0xFFu);
						p[1] = static_cast<uint8_t>((w >> 16) & 0xFFu);
						p[2] = static_cast<uint8_t>((w >> 8) & 0xFFu);
						p[3] = static_cast<uint8_t>(w & 0xFFu);
					}

				uint64_t counter = 0;
				auto feed = [&](const std::vector<uint8_t>& buf) {
					++counter;
					VideoFrame vf(const_cast<uint8_t*>(buf.data()), counter, 0, nullptr);
					return fmt.AnalyzeFrame(vf);
				};

				// Lock Title 1 and drive into Phase::Static (6 held + 1 static).
				for (int k = 0; k < 3; ++k)
					Assert::IsTrue(feed(goodBytes) == VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
				for (int k = 0; k < 7; ++k)
					Assert::IsTrue(feed(damaged) == VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
				Assert::IsTrue(ext->Hold().CurrentPhase() == DvMetadataHold::Phase::Static,
					L"Title 1 enters Phase::Static after 7 rejected pictures");
				Assert::IsTrue(ext->Hold().RejectedPictures() > 0u,
					L"Title 1 records RejectedPictures > 0 before title reset");

				// No-reset control: fresh good picture in same title returns to Own but retains RejectedPictures > 0.
				Assert::IsTrue(feed(goodBytes) == VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
				Assert::IsTrue(ext->Hold().CurrentPhase() == DvMetadataHold::Phase::Own);
				Assert::IsTrue(ext->Hold().RejectedPictures() > 0u,
					L"negative control: without BeginTitle(), RejectedPictures stays > 0");

				// Re-enter Static, then exit via SDR frames (triggers BeginTitle() -> OnBeginTitle()) and enter Title 2.
				for (int k = 0; k < 7; ++k)
					Assert::IsTrue(feed(damaged) == VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE);
				Assert::IsTrue(ext->Hold().CurrentPhase() == DvMetadataHold::Phase::Static);
				for (int k = 0; k < 60; ++k)
					(void)feed(sdrBytes);

				Assert::IsTrue(feed(goodBytes) == VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE,
					L"Title 2 locks cleanly after SDR exit");
				Assert::IsTrue(ext->Hold().CurrentPhase() == DvMetadataHold::Phase::Own,
					L"Title 2 BeginTitle() resets hold phase to Own");
				Assert::AreEqual(0u, ext->Hold().RejectedPictures(),
					L"Title 2 BeginTitle() -> OnBeginTitle() resets RejectedPictures to 0");
			}

			// Part B: SetAcceptR10Containers(false) + UnpackPicture(..., acceptR10Override) on R10b and R10l.
			{
				constexpr uint32_t kW = 16u, kH = 4u;
				const size_t rowBytes = static_cast<size_t>(kW) * 4u;
				VpvDolbyVisionTunnelFormatter fmt;
				fmt.SetAcceptR10Containers(false);

				const VideoFrameEncoding encs[2] = { VideoFrameEncoding::R10b, VideoFrameEncoding::R10l };
				for (int e = 0; e < 2; ++e)
				{
					const VideoFrameEncoding enc = encs[e];
					for (int alignIdx = 0; alignIdx < 2; ++alignIdx)
					{
						const bool highAligned = (alignIdx == 1);
						std::vector<uint8_t> raw(rowBytes * kH, 0u);
						for (uint32_t y = 0; y < kH; ++y)
							for (uint32_t x = 0; x < kW; ++x)
							{
								const uint32_t r8 = (x * 13u + y * 29u + 7u) & 0xFFu;
								const uint32_t g8 = (x * 31u + y * 11u + 19u) & 0xFFu;
								const uint32_t b8 = (x * 17u + y * 37u + 43u) & 0xFFu;
								const uint32_t shift = highAligned ? 2u : 0u;
								const uint32_t r10 = r8 << shift;
								const uint32_t g10 = g8 << shift;
								const uint32_t b10 = b8 << shift;
								const uint32_t word = (r10 << 22) | (g10 << 12) | (b10 << 2);
								uint8_t* p = raw.data() + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x) * 4u;
								if (enc == VideoFrameEncoding::R10b)
								{
									p[0] = static_cast<uint8_t>((word >> 24) & 0xFFu);
									p[1] = static_cast<uint8_t>((word >> 16) & 0xFFu);
									p[2] = static_cast<uint8_t>((word >> 8) & 0xFFu);
									p[3] = static_cast<uint8_t>(word & 0xFFu);
								}
								else
								{
									p[0] = static_cast<uint8_t>(word & 0xFFu);
									p[1] = static_cast<uint8_t>((word >> 8) & 0xFFu);
									p[2] = static_cast<uint8_t>((word >> 16) & 0xFFu);
									p[3] = static_cast<uint8_t>((word >> 24) & 0xFFu);
								}
							}

						std::vector<BYTE> out(static_cast<size_t>(kW) * kH * 4u, 0u);
						Assert::IsFalse(fmt.UnpackPicture(raw.data(), out.data(), enc, rowBytes, kW, kH, highAligned, false),
							L"negative control: R10b/R10l rejected when SetAcceptR10Containers(false) and acceptR10Override=false");
						Assert::IsTrue(fmt.UnpackPicture(raw.data(), out.data(), enc, rowBytes, kW, kH, highAligned, true),
							L"acceptR10Override=true unpacks R10b/R10l even when SetAcceptR10Containers(false)");

						const bool be = DolbyVisionTunnelUnpackReference::ContainerBigEndian(enc);
						const uint32_t s = DolbyVisionTunnelUnpackReference::ContainerShift(enc, highAligned);
						const uint16_t* out16 = reinterpret_cast<const uint16_t*>(out.data());
						const size_t intensitySamples = static_cast<size_t>(kW) * kH;
						for (uint32_t y = 0; y < kH; ++y)
							for (uint32_t pair = 0; pair < kW / 2u; ++pair)
							{
								const uint8_t* p0 = raw.data() + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(pair * 2u) * 4u;
								const uint8_t* p1 = p0 + 4u;
								const uint32_t w0 = DolbyVisionTunnelUnpackReference::Word(p0, be);
								const uint32_t w1 = DolbyVisionTunnelUnpackReference::Word(p1, be);
								const uint16_t refI0 = static_cast<uint16_t>(DolbyVisionTunnelUnpackReference::Intensity(w0, s));
								const uint16_t refI1 = static_cast<uint16_t>(DolbyVisionTunnelUnpackReference::Intensity(w1, s));
								const uint16_t refC0 = static_cast<uint16_t>(DolbyVisionTunnelUnpackReference::Chroma(w0, s));
								const uint16_t refC1 = static_cast<uint16_t>(DolbyVisionTunnelUnpackReference::Chroma(w1, s));
								Assert::AreEqual(refI0, out16[static_cast<size_t>(y) * kW + pair * 2u]);
								Assert::AreEqual(refI1, out16[static_cast<size_t>(y) * kW + pair * 2u + 1u]);
								Assert::AreEqual(refC0, out16[intensitySamples + static_cast<size_t>(y) * kW + pair * 2u]);
								Assert::AreEqual(refC1, out16[intensitySamples + static_cast<size_t>(y) * kW + pair * 2u + 1u]);
							}
					}
				}
			}
		}
	};
}
