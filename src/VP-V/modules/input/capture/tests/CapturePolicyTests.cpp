// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// IN-09 + CC-17: Direct unit tests for MagewellCapturePolicy, DeckLinkCapturePolicy,
// and DeckLinkTranslatePolicy (Owner Ruling #2 fault-recovery default on Original pathway,
// mode-table rate fallback DIV-CAP-01, YCbCr12/EOTF/Rec.601 translation, and format fallback).
// CPU only; no physical capture hardware required.

#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/input/capture/VpvDeckLinkTranslate.h>
#include <VP-V/modules/input/capture/MagewellCapturePolicy.h>

#include <VP-V/modules/input/capture/DeckLinkCapturePolicy.h>
#pragma warning(push)
#pragma warning(disable : 4201 4244 4324)
#include <VP-V/modules/input/capture/GpuRgbUnpack.h>
#pragma warning(pop)
#include <VP-V/tests/SettingsTestSupport.h>
// LS-IN-CAP item 7: the hub bootstrap's registered module order (VP-V seam; header path as blue adds it next to
// core/hub/HubBootstrap.cpp) and the four modules whose names it is checked against.
#include <VP-V/core/hub/HubBootstrap.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/capture/CaptureExtension.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/motion/estimation/VectorEngineExtension.h>
#include <blackmagic_decklink/BlackMagicDeckLinkCaptureDevice.h>
#include <blackmagic_decklink/BlackMagicDeckLinkTranslate.h>
#include <magewell/MagewellBackend.h>
#ifndef VP_NO_MAGEWELL
#include <magewell/MagewellCaptureDevice.h>
#endif
#include <ConfigFile.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/modules/input/capture/CapturePayload.h>
#include <VP-V/modules/input/capture/GpuRgbUnpack.h>
#include <VP-V/modules/input/capture/SourceRing.h>
#include <VP-V/modules/input/capture/CTwoPlane420VideoFrameFormatter.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VideoFrame.h>
#include <VideoState.h>
#include <limits>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace CapturePolicyTestsNs
	{
		struct ScopedRecoverFaultsRestore
		{
			bool saved;
			ScopedRecoverFaultsRestore() : saved(MagewellBackend::RecoverFaults()) {}
			~ScopedRecoverFaultsRestore() { MagewellBackend::SetRecoverFaults(saved); }
		};

		struct ScopedTempConfig
		{
			std::string path;
			explicit ScopedTempConfig(const char* text)
			{
				static std::atomic<uint64_t> seq{ 0 };
				char dir[MAX_PATH] = {};
				GetTempPathA(MAX_PATH, dir);
				path = std::string(dir) + "vp-capture-policy-" +
					std::to_string(GetCurrentProcessId()) + "-" +
					std::to_string(seq.fetch_add(1, std::memory_order_relaxed)) + ".cfg";
				std::ofstream out(path, std::ios::binary);
				out << text;
			}
			~ScopedTempConfig()
			{
				if (!path.empty())
					std::remove(path.c_str());
			}
		};
	}

	TEST_CLASS(CapturePolicyTests)
	{
	public:
		// CC-17 / IN-09 (Owner Ruling #2): g_magewellRecoverFaults stays false on Original pathway
		// and toggles cleanly to true on VP-V and back to false on Original.
		TEST_METHOD(MagewellRecoverFaultsDefaultsFalseOnOriginalAndTogglesOnVpv)
		{
			CapturePolicyTestsNs::ScopedRecoverFaultsRestore guard;

			// Cold-start / Original pathway contract: false before VP-V enables it.
			Assert::IsFalse(guard.saved,
				L"Owner Ruling #2: MagewellBackend::RecoverFaults must default to false (Original pathway safe)");

			// Explicitly apply Original pathway (false): remains false.
			MagewellBackend::SetRecoverFaults(false);
			Assert::IsFalse(MagewellBackend::RecoverFaults(), L"Original pathway must keep RecoverFaults false");

			// Same-input negative control (Rule 3): VP-V pathway turns recovery ON.
			MagewellBackend::SetRecoverFaults(true);
			Assert::IsTrue(MagewellBackend::RecoverFaults(), L"negative control: VP-V enable must set RecoverFaults true");

			// Returning to Original pathway restores false.
			MagewellBackend::SetRecoverFaults(false);
			Assert::IsFalse(MagewellBackend::RecoverFaults(), L"returning to Original pathway must restore RecoverFaults false");

#ifndef VP_NO_MAGEWELL
			// Pure MagewellCapturePolicy helper invariants: missed-frame calculation, backoff, chromaticity ordering.
			Assert::AreEqual<uint64_t>(0ull, MagewellBackend::MissedFramesBetween(100000, 100000, 166833, 1000));
			Assert::AreEqual<uint64_t>(0ull, MagewellBackend::MissedFramesBetween(100000, 266833, 166833, 1000));
			Assert::AreEqual<uint64_t>(2ull, MagewellBackend::MissedFramesBetween(100000, 100000 + 3 * 166833, 166833, 1000),
				L"3 frame periods elapsed means 2 missed frames");
			Assert::AreEqual<uint64_t>(0ull, MagewellBackend::MissedFramesBetween(100000, 100000 + 50 * 166833, 166833, 10),
				L"gaps exceeding maxGapFrames return 0");
			Assert::AreEqual<uint64_t>(0ull, MagewellBackend::MissedFramesBetween(100000, 266833, 0, 1000),
				L"zero framePeriod100ns returns 0");

			Assert::AreEqual<uint32_t>(250u, MagewellBackend::RecoverableFaultBackoffMs(0));
			Assert::AreEqual<uint32_t>(250u, MagewellBackend::RecoverableFaultBackoffMs(1));
			Assert::AreEqual<uint32_t>(500u, MagewellBackend::RecoverableFaultBackoffMs(2));
			Assert::AreEqual<uint32_t>(1000u, MagewellBackend::RecoverableFaultBackoffMs(3));
			Assert::AreEqual<uint32_t>(30000u, MagewellBackend::RecoverableFaultBackoffMs(20),
				L"backoff caps at 30000 ms");

			const auto t0 = std::chrono::steady_clock::now();
			const auto tFuture = t0 + std::chrono::milliseconds(500);
			Assert::IsTrue(MagewellBackend::RecoverableHoldOff(false, 1, false, t0, tFuture));
			Assert::IsFalse(MagewellBackend::RecoverableHoldOff(true, 1, false, t0, tFuture), L"active state ends hold-off");
			Assert::IsFalse(MagewellBackend::RecoverableHoldOff(false, 1, true, t0, tFuture), L"real signal change ends hold-off");
			Assert::IsFalse(MagewellBackend::RecoverableHoldOff(false, 1, false, tFuture, t0), L"expired retry window ends hold-off");

			// BT.2020 chromaticity primaries in shuffled wire order -> ordered to R, G, B.
			const double px[3] = { 0.170, 0.708, 0.131 };   // G, R, B
			const double py[3] = { 0.797, 0.292, 0.046 };
			int rIdx = -1, gIdx = -1, bIdx = -1;
			MagewellBackend::OrderPrimariesByChromaticity(px, py, rIdx, gIdx, bIdx);
			Assert::AreEqual(1, rIdx);
			Assert::AreEqual(0, gIdx);
			Assert::AreEqual(2, bIdx);
#endif
		}

		// IN-09 (DIV-CAP-01): DeckLink DeliveryModeFps prefers card-reported rate, falls back to mode table,
		// and returns 0.0 (never throws) on an unknown mode with invalid card rate.
		TEST_METHOD(DeckLinkDeliveryModeFpsPrefersCardRateAndFallsBackCleanly)
		{
			constexpr double kExactNtsc60 = 60000.0 / 1001.0;
			constexpr double kExactFilm24 = 24000.0 / 1001.0;

			// Card rate overrides mode enum rate.
			Assert::AreEqual(kExactNtsc60,
				VpvCapturePolicy::DeckLinkDeliveryModeFps(1001, 60000, bmdModeHD1080p24), 1e-12,
				L"valid card duration/scale must take precedence over mode table");

			// Invalid card rate (0/0) falls back to mode table.
			Assert::AreEqual(kExactFilm24,
				VpvCapturePolicy::DeckLinkDeliveryModeFps(0, 0, bmdModeHD1080p2398), 1e-9,
				L"zero card duration/scale must fall back to mode table rate");

			// Negative control: unknown mode with zero card rate returns 0.0 without throwing.
			const auto kUnknownMode = static_cast<BMDDisplayMode>(0x5A5A5A5A);
			Assert::AreEqual(0.0,
				VpvCapturePolicy::DeckLinkDeliveryModeFps(0, 0, kUnknownMode), 0.0,
				L"negative control: unknown mode + zero card rate must return 0.0 without throwing");
		}

		// IN-09: DeckLinkTranslatePolicy YCbCr12 preference parsing, bit-flag rewrites, EOTF & Rec.601 rules.
		TEST_METHOD(DeckLinkTranslatePolicyYCbCr12EotfAndColorSpaceRules)
		{
			using Choice = VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture;
			Choice choice = Choice::Off;
			Assert::IsTrue(ParseDeckLinkYCbCr12Capture("auto", choice));
			Assert::IsTrue(choice == Choice::V210, L"auto defaults to V210");
			Assert::IsTrue(ParseDeckLinkYCbCr12Capture("V210", choice));
			Assert::IsTrue(choice == Choice::V210);
			Assert::IsTrue(ParseDeckLinkYCbCr12Capture("rgb12", choice));
			Assert::IsTrue(choice == Choice::Rgb12);
			Assert::IsTrue(ParseDeckLinkYCbCr12Capture("off", choice));
			Assert::IsTrue(choice == Choice::Off);
			// Negative control: unknown value rejected.
			Assert::IsFalse(ParseDeckLinkYCbCr12Capture("rgb10", choice), L"negative control: invalid choice rejected");

			// ConfigFile parsing (valid + invalid negative control).
			{
				CapturePolicyTestsNs::ScopedTempConfig cfg("[decklink]\nycbcr_12bit_capture = rgb12\n");
				ConfigFile cf;
				Assert::IsTrue(cf.Load(cfg.path, ConfigFile::ReadPolicy::Fresh));
				std::string err;
				Choice parsed = Choice::Off;
				Assert::IsTrue(ReadDeckLinkYCbCr12Preference(cf, parsed, err));
				Assert::IsTrue(parsed == Choice::Rgb12);
				Assert::IsTrue(err.empty());
			}
			{
				CapturePolicyTestsNs::ScopedTempConfig badCfg("[decklink]\nycbcr_12bit_capture = bogus\n");
				ConfigFile cf;
				Assert::IsTrue(cf.Load(badCfg.path, ConfigFile::ReadPolicy::Fresh));
				std::string err;
				Choice parsed = Choice::V210;
				Assert::IsFalse(ReadDeckLinkYCbCr12Preference(cf, parsed, err), L"negative control: bogus value fails config parse");
				Assert::IsFalse(err.empty());
			}

			// YCbCr12 flag detection and rewrites.
			const auto ycc12 = static_cast<BMDDetectedVideoInputFormatFlags>(
				bmdDetectedVideoInputYCbCr422 | bmdDetectedVideoInput12BitDepth);
			const auto ycc10 = static_cast<BMDDetectedVideoInputFormatFlags>(
				bmdDetectedVideoInputYCbCr422 | bmdDetectedVideoInput10BitDepth);
			const auto rgb12 = static_cast<BMDDetectedVideoInputFormatFlags>(
				bmdDetectedVideoInputRGB444 | bmdDetectedVideoInput12BitDepth);
			Assert::IsTrue(DeckLinkIsYCbCr12(ycc12));
			Assert::IsFalse(DeckLinkIsYCbCr12(ycc10), L"negative control: 10-bit YCbCr is not YCbCr12");
			Assert::IsFalse(DeckLinkIsYCbCr12(rgb12), L"negative control: 12-bit RGB is not YCbCr12");

			const auto asRgb = DeckLinkYCbCr12AsRgb12(ycc12);
			Assert::IsTrue((asRgb & bmdDetectedVideoInputRGB444) != 0 && (asRgb & bmdDetectedVideoInputYCbCr422) == 0);
			Assert::IsTrue((asRgb & bmdDetectedVideoInput12BitDepth) != 0);
			const auto asV210 = DeckLinkYCbCr12AsV210(ycc12);
			Assert::IsTrue((asV210 & bmdDetectedVideoInput10BitDepth) != 0 && (asV210 & bmdDetectedVideoInput12BitDepth) == 0);
			Assert::IsTrue((asV210 & bmdDetectedVideoInputYCbCr422) != 0);
			// Negative control: non-YCbCr12 flags returned unchanged.
			Assert::AreEqual<unsigned>(static_cast<unsigned>(ycc10), static_cast<unsigned>(DeckLinkYCbCr12AsRgb12(ycc10)));
			Assert::AreEqual<unsigned>(static_cast<unsigned>(rgb12), static_cast<unsigned>(DeckLinkYCbCr12AsV210(rgb12)));

			// Rec.601 capture_display_fixes on vs off + non-SD raster rate-family fallback.
			bool otherRaster = true;
			Assert::IsTrue(Translate(bmdColorspaceRec709, 1080, true, 59.94, &otherRaster) == ColorSpace::REC_709 && !otherRaster);
			Assert::IsTrue(Translate(bmdColorspaceRec2020, 2160, true, 23.976, &otherRaster) == ColorSpace::BT_2020 && !otherRaster);
			Assert::IsTrue(Translate(bmdColorspaceRec601, 486, false, 59.94, &otherRaster) == ColorSpace::UNKNOWN && !otherRaster);
			Assert::IsTrue(Translate(bmdColorspaceRec601, 486, true, 59.94, &otherRaster) == ColorSpace::REC_601_525 && !otherRaster);
			Assert::IsTrue(Translate(bmdColorspaceRec601, 576, false, 50.0, &otherRaster) == ColorSpace::REC_601_576 && !otherRaster);
			Assert::IsTrue(Translate(bmdColorspaceRec601, 576, true, 50.0, &otherRaster) == ColorSpace::REC_601_625 && !otherRaster);
			Assert::IsTrue(Translate(bmdColorspaceRec601, 1080, true, 50.0, &otherRaster) == ColorSpace::REC_601_625 && otherRaster);
			Assert::IsTrue(Translate(bmdColorspaceRec601, 1080, true, 59.94, &otherRaster) == ColorSpace::REC_601_525 && otherRaster);

			bool threwBadColorSpace = false;
			try { (void)Translate(static_cast<BMDColorspace>(0x7FFFFFFF), 1080, true, 59.94); }
			catch (const std::runtime_error&) { threwBadColorSpace = true; }
			Assert::IsTrue(threwBadColorSpace, L"negative control: unknown BMDColorspace must throw");
		}

		// IN-09: DeckLink mode translation table-authoritative vs custom fallback + pixel format fallback.
		TEST_METHOD(DeckLinkDisplayModeAndPixelFormatFallbackTables)
		{
			// Known table mode uses exact table rationals even if caller passes 0 duration/scale.
			const DisplayModeSharedPtr known = TranslateDeckLinkDisplayMode(
				bmdModeHD1080p2398, 1920, 1080, 0, 0, bmdProgressiveFrame);
			Assert::IsNotNull(known.get());
			Assert::AreEqual(1920u, known->FrameWidth());
			Assert::AreEqual(1080u, known->FrameHeight());
			Assert::IsFalse(known->IsInterlaced());
			Assert::AreEqual(24000.0 / 1001.0, known->RefreshRateHz(), 1e-9);

			// Unknown mode with valid card-reported geometry & rational rate builds cleanly without throwing.
			const auto kCustomMode = static_cast<BMDDisplayMode>(0x5A5A5A5A);
			const DisplayModeSharedPtr custom = TranslateDeckLinkDisplayMode(
				kCustomMode, 2560, 1440, 1001, 60000, bmdUpperFieldFirst);
			Assert::IsNotNull(custom.get());
			Assert::AreEqual(2560u, custom->FrameWidth());
			Assert::AreEqual(1440u, custom->FrameHeight());
			Assert::IsTrue(custom->IsInterlaced());
			Assert::IsTrue(custom->FirstFieldOrder() == DisplayMode::FieldOrder::TopFirst);
			Assert::AreEqual(60000.0 / 1001.0, custom->RefreshRateHz(), 1e-9);

			// Negative controls: unknown mode with invalid dimensions/rate or null IDeckLinkDisplayMode throws.
			bool threwZeroGeom = false;
			try { (void)TranslateDeckLinkDisplayMode(kCustomMode, 0, 1080, 1001, 60000, bmdProgressiveFrame); }
			catch (const std::runtime_error&) { threwZeroGeom = true; }
			Assert::IsTrue(threwZeroGeom, L"negative control: unknown mode with zero width must throw");

			bool threwNullMode = false;
			try { (void)TranslateDeckLinkDisplayMode(static_cast<IDeckLinkDisplayMode*>(nullptr)); }
			catch (const std::runtime_error&) { threwNullMode = true; }
			Assert::IsTrue(threwNullMode, L"negative control: null IDeckLinkDisplayMode must throw");

			// Pixel format resolution: preferred when supported, canonical fallback when unsupported.
			VpvDeckLinkCaptureFormatPreferences prefs;
			prefs.rgb10 = bmdFormat10BitRGBX;
			const auto rgb10Flags = static_cast<BMDDetectedVideoInputFormatFlags>(
				bmdDetectedVideoInputRGB444 | bmdDetectedVideoInput10BitDepth);
			const BMDPixelFormat canonical = CanonicalDeckLinkCapturePixelFormat(rgb10Flags);
			bool usedFallback = true;
			const BMDPixelFormat supportedPreferred = ResolveDeckLinkCapturePixelFormat(
				rgb10Flags, prefs, [](BMDPixelFormat) { return true; }, usedFallback);
			Assert::AreEqual<unsigned>(static_cast<unsigned>(bmdFormat10BitRGBX), static_cast<unsigned>(supportedPreferred));
			Assert::IsFalse(usedFallback, L"supported preferred format must not report fallback");

			usedFallback = false;
			const BMDPixelFormat fallbackFmt = ResolveDeckLinkCapturePixelFormat(
				rgb10Flags, prefs, [canonical](BMDPixelFormat fmt) { return fmt == canonical; }, usedFallback);
			Assert::AreEqual<unsigned>(static_cast<unsigned>(canonical), static_cast<unsigned>(fallbackFmt));
			Assert::IsTrue(usedFallback, L"negative control: unsupported preferred format must fall back to canonical with usedFallback=true");
		}

		// Interconnect MEDIUM-2 (Item 9): GpuRgbUnpack contract precision (colorDepth / bitShift / fullRange)
		// matches the 16-bit rgba16 container for 12-bit R12B/R12L (12/4), 10-bit R10b/R10l (10/6),
		// 16-bit limited R210 (16/0), and 8-bit ARGB/BGRA (8/8) — never hardcoded 10/6 on 12-bit captures.
		TEST_METHOD(RawRgbUnpackContractPrecisionMatchesBitDepthForR12R10R210And8Bit)
		{
			struct Case
			{
				VideoFrameEncoding enc;
				bool fullRange;
				int colorDepth;
				int bitShift;
			};
			const Case cases[] = {
				{ VideoFrameEncoding::R12B,      true,  12, 4 },
				{ VideoFrameEncoding::R12L,      true,  12, 4 },
				{ VideoFrameEncoding::R10b,      false, 10, 6 },
				{ VideoFrameEncoding::R10l,      false, 10, 6 },
				{ VideoFrameEncoding::R210,      false, 16, 0 },
				{ VideoFrameEncoding::ARGB_8BIT, true,   8, 8 },
				{ VideoFrameEncoding::BGRA_8BIT, true,   8, 8 },
			};
			for (const Case& c : cases)
			{
				Assert::IsTrue(GpuRgbUnpack::Supports(c.enc), L"RGB encoding must be supported by GpuRgbUnpack");
				const VideoFrameFormatterOutputContract contract = GpuRgbUnpack::Contract(c.enc);
				Assert::AreEqual(c.fullRange, contract.sampleRange == VideoFrameSampleRange::FULL);
				Assert::AreEqual<int>(c.colorDepth, static_cast<int>(contract.colorDepth));
				Assert::AreEqual<int>(c.bitShift, static_cast<int>(contract.bitShift));
				Assert::AreEqual(16, static_cast<int>(contract.colorDepth) + static_cast<int>(contract.bitShift),
					L"rgba16 container invariant: colorDepth + bitShift == 16");
			}

			// Negative controls (Rule 3): 12-bit R12B/R12L Contract must NOT report the old hardcoded 10/6,
			// and non-RGB YCbCr encodings must not be accepted by GpuRgbUnpack::Supports.
			const VideoFrameFormatterOutputContract r12b = GpuRgbUnpack::Contract(VideoFrameEncoding::R12B);
			const VideoFrameFormatterOutputContract r12l = GpuRgbUnpack::Contract(VideoFrameEncoding::R12L);
			Assert::AreNotEqual<int>(10, static_cast<int>(r12b.colorDepth));
			Assert::AreNotEqual<int>(6, static_cast<int>(r12b.bitShift));
			Assert::AreNotEqual<int>(10, static_cast<int>(r12l.colorDepth));
			Assert::AreNotEqual<int>(6, static_cast<int>(r12l.bitShift));
			Assert::IsFalse(GpuRgbUnpack::Supports(VideoFrameEncoding::V210));
			Assert::IsFalse(GpuRgbUnpack::Supports(VideoFrameEncoding::UYVY));
			Assert::IsFalse(GpuRgbUnpack::Supports(VideoFrameEncoding::P010));
		}

		// Interconnect LOW-3 (Item 14): ExtensionHub::OnLifecycle iterates modules in forward order, so
		// HubBootstrap MUST register CaptureExtension AFTER VectorEngineExtension and SkeletonModule
		// (ensuring MotionAheadProducer stops and SkeletonModule joins its lane worker before EarlyUpload::Close()).
		// LS-IN-CAP item 7 (S01 L13): the order is the hub bootstrap's REGISTERED module order, queried at run time through
		// the VP-V seam HubBootstrap::RegisteredModuleOrderForTest() (ls-in-cap-spec.md 7), no longer a grep of the source
		// text (which needed the source tree at test time and passed on comments or dead code). The module names come from
		// the modules themselves (kName / Name()), not restated here: the seam's table (VPV_HUB_MODULE_TABLE in
		// core/hub/HubBootstrap.h) holds literal copies of those names, so a table name that drifts from its module's
		// Name() is caught as a missing module.
		// Negative control: the same order check rejects the runtime order with CaptureExtension swapped before
		// SkeletonModule, and with VectorEngineExtension swapped after CaptureExtension.
		// RED on the base: the seam does not exist.
		TEST_METHOD(HubBootstrapOrdersCaptureExtensionAfterVectorEngineAndSkeleton)
		{
			using namespace Vpv::Hub;
			const std::vector<std::string> order = HubBootstrap::RegisteredModuleOrderForTest();
			const std::string vectorEngine = VpMotion::VectorEngineExtension::kName;
			const std::string planes = Vpv::Capture::SourcePlanesModule().Name();
			const std::string skeleton = Vpv::Skeleton::SkeletonModule::kName;
			const std::string capture = Vpv::Capture::CaptureExtension().Name();
			auto position = [](const std::vector<std::string>& names, const std::string& name)
			{
				const auto it = std::find(names.begin(), names.end(), name);
				return it == names.end() ? std::string::npos : static_cast<size_t>(it - names.begin());
			};
			// The three LOW-3 / H-01 rules on any order; the reason of the first broken one, empty when all hold.
			auto broken = [&](const std::vector<std::string>& names) -> std::wstring
			{
				const size_t posVec = position(names, vectorEngine), posPlanes = position(names, planes);
				const size_t posSkel = position(names, skeleton), posCap = position(names, capture);
				if (posVec == std::string::npos || posPlanes == std::string::npos || posSkel == std::string::npos ||
					posCap == std::string::npos)
					return L"all four modules must be in the hub bootstrap table under their own Name() (missing or drifted name)";
				if (!(posPlanes < posSkel))
					return L"SourcePlanesModule must remain strictly before SkeletonModule (H-01)";
				if (!(posVec < posCap))
					return L"LOW-3: VectorEngineExtension must precede CaptureExtension so MotionAheadProducer stops before EarlyUpload::Close()";
				if (!(posSkel < posCap))
					return L"LOW-3: SkeletonModule must precede CaptureExtension so lane workers join before EarlyUpload::Close()";
				return std::wstring();
			};
			const std::wstring why = broken(order);
			Assert::IsTrue(why.empty(), why.c_str());

			// Negative controls on the runtime order itself.
			auto swapped = [&](const std::string& first, const std::string& second)
			{
				std::vector<std::string> names = order;
				std::iter_swap(names.begin() + static_cast<std::ptrdiff_t>(position(names, first)),
					names.begin() + static_cast<std::ptrdiff_t>(position(names, second)));
				return names;
			};
			Assert::IsFalse(broken(swapped(skeleton, capture)).empty(), L"negative control: CaptureExtension before SkeletonModule is caught");
			Assert::IsFalse(broken(swapped(vectorEngine, capture)).empty(),
				L"negative control: CaptureExtension before VectorEngineExtension is caught");
		}
	};

	TEST_CLASS(GroupBAuditCaptureAndCodeUnitTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(M102_FloatTextureResampledFromShifted16BitUnormPreservesBitShiftScale)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M102_FloatTextureResampledFromShifted16BitUnormPreservesBitShiftScale)
		{
			pl_fmt_t floatFmt = {};
			floatFmt.type = PL_FMT_FLOAT;
			pl_tex_t floatTex = {};
			floatTex.params.format = &floatFmt;

			// P010 uploaded as R16_UNORM (sample_depth=16, color_depth=10, bit_shift=6) then resampled into PL_FMT_FLOAT:
			// exact 10-bit code step in normalized [0, 1] texture units is 2^6 / (2^16 - 1) = 64 / 65535.
			pl_bit_encoding p010Bits = {};
			p010Bits.sample_depth = 16;
			p010Bits.color_depth = 10;
			p010Bits.bit_shift = 6;

			const double expectedP010Unit = 64.0 / 65535.0;
			const double actualP010Unit = ::VpvGpu::CodeUnit(&floatTex, p010Bits, 10);
			Assert::AreEqual(expectedP010Unit, actualP010Unit, 1e-12);
			Assert::AreEqual((940.0 * 64.0) / 65535.0, 940.0 * actualP010Unit, 1e-9);

			// Negative control: unshifted 10-bit float domain (1 / 1023) is measurably larger (~9.4e-7 per code, ~1 LSB at white).
			pl_bit_encoding native10Bits = {};
			native10Bits.sample_depth = 10;
			native10Bits.color_depth = 10;
			native10Bits.bit_shift = 0;
			const double native10Unit = ::VpvGpu::CodeUnit(&floatTex, native10Bits, 10);
			Assert::AreEqual(1.0 / 1023.0, native10Unit, 1e-12);
			Assert::IsTrue(std::abs(native10Unit - actualP010Unit) > 9.0e-7);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M402_TwoPlane420And422UploadRowSpanAndChromaLocationPropagation)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M402_TwoPlane420And422UploadRowSpanAndChromaLocationPropagation)
		{
			// Production 2-plane 4:2:0 row spans (P010 / NV12 / P016): height + ceil(height / 2).
			for (const VideoFrameEncoding enc420 : { VideoFrameEncoding::P010, Vpv::FileEncoding::kNv12, Vpv::FileEncoding::kP016 })
			{
				Assert::AreEqual(1620, ::Vpv::Capture::EarlyUploadRowsFor(enc420, 1080));
				Assert::AreEqual(1622, ::Vpv::Capture::EarlyUploadRowsFor(enc420, 1081));
				Assert::AreEqual(0, ::Vpv::Capture::EarlyUploadRowsFor(enc420, 0));
				Assert::AreEqual(0, ::Vpv::Capture::EarlyUploadRowsFor(enc420, -1));
			}

			// Production 2-plane 4:2:2 row spans (P210): 2 * height.
			Assert::AreEqual(2160, ::Vpv::Capture::EarlyUploadRowsFor(VideoFrameEncoding::P210, 1080));
			Assert::AreEqual(2162, ::Vpv::Capture::EarlyUploadRowsFor(VideoFrameEncoding::P210, 1081));

			// Single-plane encodings remain luma-height only.
			for (const VideoFrameEncoding encSingle : { VideoFrameEncoding::V210, VideoFrameEncoding::UYVY, VideoFrameEncoding::R210, VideoFrameEncoding::R12B })
				Assert::AreEqual(1080, ::Vpv::Capture::EarlyUploadRowsFor(encSingle, 1080));

			// Production PayloadExtension -> EarlyUploadRowsOf -> SourceRing::Decode propagation for P210 + PL_CHROMA_LEFT.
			auto payloadP210 = std::make_shared<::Vpv::Capture::PayloadExtension>();
			payloadP210->rawEncoding = VideoFrameEncoding::P210;
			payloadP210->earlyHeight = 1080;
			payloadP210->earlyUploadRows = ::Vpv::Capture::EarlyUploadRowsFor(VideoFrameEncoding::P210, 1080);
			payloadP210->rawChromaLocation = static_cast<int>(PL_CHROMA_LEFT);
			Assert::AreEqual(2160, ::Vpv::Capture::EarlyUploadRowsOf(*payloadP210));

			VpSkeleton::AheadFrame afP210 = {};
			afP210.seq = 402u;
			afP210.width = 1920;
			afP210.height = 1080;
			afP210.extension = std::static_pointer_cast<void>(payloadP210);
			::Vpv::Capture::SourceRing::Entry decodedP210 = {};
			::Vpv::Capture::SourceRing::Decode(afP210, decodedP210);
			Assert::AreEqual<int32_t>(1080, decodedP210.height);
			Assert::AreEqual<int32_t>(2160, decodedP210.uploadedRows);
			Assert::AreEqual<int32_t>(2160, decodedP210.uploadRows);
			Assert::AreEqual<int32_t>(static_cast<int32_t>(PL_CHROMA_LEFT), decodedP210.chromaLocation);

			// Negative control: unset earlyUploadRows falls back to earlyHeight (1080 < 2160), and center chroma siting
			// (0.0 offset) differs by 0.5 chroma pel from MPEG-2/H.264 left siting (-0.5 pel).
			auto payloadFallback = std::make_shared<::Vpv::Capture::PayloadExtension>();
			payloadFallback->rawEncoding = VideoFrameEncoding::V210;
			payloadFallback->earlyHeight = 1080;
			payloadFallback->earlyUploadRows = 0;
			payloadFallback->rawChromaLocation = static_cast<int>(PL_CHROMA_UNKNOWN);
			Assert::AreEqual(1080, ::Vpv::Capture::EarlyUploadRowsOf(*payloadFallback));

			VpSkeleton::AheadFrame afFallback = {};
			afFallback.seq = 403u;
			afFallback.width = 1920;
			afFallback.height = 1080;
			afFallback.extension = std::static_pointer_cast<void>(payloadFallback);
			::Vpv::Capture::SourceRing::Entry decodedFallback = {};
			::Vpv::Capture::SourceRing::Decode(afFallback, decodedFallback);
			Assert::AreEqual<int32_t>(1080, decodedFallback.uploadedRows);
			Assert::AreEqual<int32_t>(static_cast<int32_t>(PL_CHROMA_UNKNOWN), decodedFallback.chromaLocation);
			Assert::IsTrue(decodedFallback.uploadedRows < decodedP210.uploadedRows);
			float leftOffX = 0.0f, leftOffY = 0.0f;
			float centerOffX = 0.0f, centerOffY = 0.0f;
			pl_chroma_location_offset(PL_CHROMA_LEFT, &leftOffX, &leftOffY);
			pl_chroma_location_offset(PL_CHROMA_CENTER, &centerOffX, &centerOffY);
			Assert::AreEqual(-0.5f, leftOffX, 1e-6f);
			Assert::AreEqual(0.0f, centerOffX, 1e-6f);
			Assert::IsTrue(std::abs(leftOffX - centerOffX) > 0.25f);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M403_GpuRgbUnpackRangeAwareLumaOptInAndLimitedRgbBlackFloor)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M403_GpuRgbUnpackRangeAwareLumaOptInAndLimitedRgbBlackFloor)
		{
			::GpuRgbUnpack unpack(nullptr, nullptr);
			// Negative/contract control: Original pathway default remains false until opted in by VP-V capture/motion hosts.
			Assert::IsFalse(unpack.RangeAwareLuma());
			unpack.SetRangeAwareLuma(true);
			Assert::IsTrue(unpack.RangeAwareLuma());

			// Production RGB range representation & capture range override resolution (replaces tautological constant math).
			const ::GpuRgbUnpack::TextureRepr argbLimited =
				::GpuRgbUnpack::Repr(VideoFrameEncoding::ARGB_8BIT, ::GpuRgbUnpack::RangeOverride::Limited);
			const ::GpuRgbUnpack::TextureRepr argbFull =
				::GpuRgbUnpack::Repr(VideoFrameEncoding::ARGB_8BIT, ::GpuRgbUnpack::RangeOverride::Full);
			Assert::IsTrue(!argbLimited.full && argbLimited.colorDepth == 8 && argbLimited.bitShift == 8);
			Assert::IsTrue(argbFull.full && argbFull.colorDepth == 8 && argbFull.bitShift == 8);

			const int encLimited = ::Vpv::Capture::EncodeSourceRangeOverride("limited");
			const int encFull = ::Vpv::Capture::EncodeSourceRangeOverride("full");
			const int encAuto = ::Vpv::Capture::EncodeSourceRangeOverride("auto");
			Assert::AreEqual(1, encLimited);
			Assert::AreEqual(2, encFull);
			Assert::AreEqual(0, encAuto);
			Assert::AreEqual(0, ::Vpv::Capture::EncodeSourceRangeOverride(""));
			Assert::IsFalse(::Vpv::Capture::ResolveRawFullRange(true, encLimited));
			Assert::IsTrue(::Vpv::Capture::ResolveRawFullRange(false, encFull));
			Assert::IsTrue(::Vpv::Capture::ResolveRawFullRange(true, encAuto));
			Assert::IsFalse(::Vpv::Capture::ResolveRawFullRange(false, encAuto));

			// Production VpvAnalysisLumaSource decode on studio-limited 8-bit ARGB (pixel 0 = 16 black, pixel 1 = 235 white):
			// under Limited range, black maps to studio floor 64 and white to 940; misinterpreting as Full lifts black above 64.
			constexpr int w = 4, h = 4;
			constexpr size_t rowBytes = static_cast<size_t>(w) * 4u;
			std::vector<uint8_t> argb(rowBytes * static_cast<size_t>(h), 0u);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					uint8_t* px = argb.data() + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x) * 4u;
					const uint8_t v = (x == 0) ? 16u : 235u;
					px[0] = 255u;
					px[1] = v;
					px[2] = v;
					px[3] = v;
				}
			}
			const VpvAnalysisLumaSource srcLimited(
				argb.data(), argb.size(), w, h, rowBytes, 0u,
				AnalysisLumaFormat::NativeRgb, VideoFrameEncoding::ARGB_8BIT, ColorSpace::REC_709,
				1u, 0u, nullptr, AnalysisLumaRange::Limited, false, true);
			const VpvAnalysisLumaSource srcFullMisinterpreted(
				argb.data(), argb.size(), w, h, rowBytes, 0u,
				AnalysisLumaFormat::NativeRgb, VideoFrameEncoding::ARGB_8BIT, ColorSpace::REC_709,
				1u, 0u, nullptr, AnalysisLumaRange::Full, false, true);
			Assert::IsTrue(srcLimited.IsValid() && srcFullMisinterpreted.IsValid());

			AnalysisLumaSample limBlack = {}, limWhite = {}, fullBlack = {}, fullWhite = {};
			Assert::IsTrue(srcLimited.Sample(0, 0, limBlack) && srcLimited.Sample(1, 0, limWhite));
			Assert::IsTrue(srcFullMisinterpreted.Sample(0, 0, fullBlack) && srcFullMisinterpreted.Sample(1, 0, fullWhite));
			Assert::AreEqual<uint16_t>(64u, limBlack.luma);
			Assert::AreEqual<uint16_t>(940u, limWhite.luma);
			Assert::AreNotEqual(limBlack.luma, fullBlack.luma);
			Assert::IsTrue(fullBlack.luma > 64u, L"Misinterpreting limited RGB black (16) as full-range lifts analysis luma above studio floor 64");
			Assert::AreNotEqual(limWhite.luma, fullWhite.luma);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M403b_GpuRgbUnpackProductionReprAndContractDistinguishLimitedAndFullRgb)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M403b_GpuRgbUnpackProductionReprAndContractDistinguishLimitedAndFullRgb)
		{
			bool recognised = false;
			Assert::IsTrue(::GpuRgbUnpack::ParseRangeOverride("limited", &recognised) == ::GpuRgbUnpack::RangeOverride::Limited && recognised);
			Assert::IsTrue(::GpuRgbUnpack::ParseRangeOverride("full", &recognised) == ::GpuRgbUnpack::RangeOverride::Full && recognised);
			Assert::IsTrue(::GpuRgbUnpack::ParseRangeOverride("bogus", &recognised) == ::GpuRgbUnpack::RangeOverride::Auto && !recognised);

			const ::GpuRgbUnpack::TextureRepr r210Auto =
				::GpuRgbUnpack::Repr(VideoFrameEncoding::R210, ::GpuRgbUnpack::RangeOverride::Auto);
			const ::GpuRgbUnpack::TextureRepr r210Full =
				::GpuRgbUnpack::Repr(VideoFrameEncoding::R210, ::GpuRgbUnpack::RangeOverride::Full);
			const ::GpuRgbUnpack::TextureRepr r12Auto =
				::GpuRgbUnpack::Repr(VideoFrameEncoding::R12L, ::GpuRgbUnpack::RangeOverride::Auto);
			Assert::IsFalse(r210Auto.full);
			Assert::AreEqual(16, r210Auto.colorDepth);
			Assert::AreEqual(0, r210Auto.bitShift);
			// Negative/override control: R210 under Full range keeps raw 10-bit words shifted by 6 instead of 16-bit limited levels.
			Assert::IsTrue(r210Full.full);
			Assert::AreEqual(10, r210Full.colorDepth);
			Assert::AreEqual(6, r210Full.bitShift);
			Assert::IsTrue(r12Auto.full && r12Auto.colorDepth == 12 && r12Auto.bitShift == 4);
			const auto r210Contract = ::GpuRgbUnpack::Contract(VideoFrameEncoding::R210);
			Assert::IsTrue(r210Contract.sampleRange == VideoFrameSampleRange::LIMITED);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TwoPlane420FormatterPreInitAndBoundsAndMissedFramesCrossZero)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TwoPlane420FormatterPreInitAndBoundsAndMissedFramesCrossZero)
		{
			// 1. CTwoPlane420VideoFrameFormatter pre-init throw, null/invalid/odd-width state guards, and max-dimension contract.
			CTwoPlane420VideoFrameFormatter formatter;
			Assert::AreEqual(0L, formatter.GetOutFrameSize(), L"uninitialized formatter reports 0 output bytes");
			uint8_t dummyIn[16] = {};
			uint8_t dummyOut[16] = {};
			VideoFrame dummyFrame(dummyIn, 1, 0, nullptr);
			bool threwPreInit = false;
			try { (void)formatter.FormatVideoFrame(dummyFrame, dummyOut); }
			catch (const std::runtime_error&) { threwPreInit = true; }
			Assert::IsTrue(threwPreInit, L"FormatVideoFrame before OnVideoState must throw std::runtime_error");

			VideoStateComPtr nullState;
			bool threwNullState = false;
			try { formatter.OnVideoState(nullState); }
			catch (const std::runtime_error&) { threwNullState = true; }
			Assert::IsTrue(threwNullState, L"OnVideoState(nullptr) must throw std::runtime_error");

			VideoStateComPtr invalidState = new VideoState();
			invalidState->valid = false;
			bool threwInvalidState = false;
			try { formatter.OnVideoState(invalidState); }
			catch (const std::runtime_error&) { threwInvalidState = true; }
			Assert::IsTrue(threwInvalidState, L"OnVideoState on default invalid VideoState (missing displayMode) must throw std::runtime_error");

			VideoStateComPtr unsupportedEncState = new VideoState();
			unsupportedEncState->valid = true;
			unsupportedEncState->videoFrameEncoding = VideoFrameEncoding::V210;
			unsupportedEncState->displayMode = std::make_shared<DisplayMode>(1920u, 1080u, false, 60000u, 1000u);
			bool threwUnsupportedEnc = false;
			try { formatter.OnVideoState(unsupportedEncState); }
			catch (const std::runtime_error&) { threwUnsupportedEnc = true; }
			Assert::IsTrue(threwUnsupportedEnc, L"OnVideoState with non-two-plane-420 encoding must throw std::runtime_error");

			VideoStateComPtr oddWidthState = new VideoState();
			oddWidthState->valid = true;
			oddWidthState->videoFrameEncoding = VideoFrameEncoding::P010;
			oddWidthState->displayMode = std::make_shared<DisplayMode>(1921u, 1080u, false, 60000u, 1000u);
			std::string oddErr;
			try { formatter.OnVideoState(oddWidthState); }
			catch (const std::runtime_error& e) { oddErr = e.what(); }
			Assert::IsTrue(oddErr.find("odd frame width is not supported") != std::string::npos,
				L"OnVideoState with odd frame width 1921x1080 must throw std::runtime_error");

			// Note: Bill's DisplayMode constructor caps dimensions at 10000x10000 (DisplayMode.cpp:27-31),
			// so 10000x10000 exercises the live OnVideoState ceiling while OutRowBytes/ChromaRows verify > LONG_MAX arithmetic.
			VideoStateComPtr validMax = new VideoState();
			validMax->valid = true;
			validMax->videoFrameEncoding = VideoFrameEncoding::P010;
			validMax->displayMode = std::make_shared<DisplayMode>(10000u, 10000u, false, 60000u, 1000u);
			formatter.OnVideoState(validMax);
			Assert::AreEqual(300000000L, formatter.GetOutFrameSize(), L"10000x10000 P010 output frame size");
			Assert::IsFalse(formatter.FormatVideoFrame(dummyFrame, nullptr), L"null outBuffer returns false");

			const size_t hugeBytes = CTwoPlane420VideoFrameFormatter::OutRowBytes(40000u) *
				static_cast<size_t>(40000u + CTwoPlane420VideoFrameFormatter::ChromaRows(40000u));
			Assert::IsTrue(hugeBytes > static_cast<size_t>((std::numeric_limits<LONG>::max)()),
				L"40000x40000 two-plane 4:2:0 exceeds LONG_MAX");

			// 2. MagewellBackend::MissedFramesBetween cross-zero int64_t spans without signed overflow.
			constexpr uint32_t kPeriod60 = 166667u;
			Assert::AreEqual<uint64_t>(3ull,
				MagewellBackend::MissedFramesBetween(-333333LL, 333333LL, kPeriod60, 60ull),
				L"cross-zero 4-period span (-333333 to +333333) yields 3 missed frames");
			Assert::AreEqual<uint64_t>(0ull,
				MagewellBackend::MissedFramesBetween((std::numeric_limits<int64_t>::min)() + 100LL, 100LL, kPeriod60, 60ull),
				L"extreme cross-zero span exceeding maxGapFrames returns 0 cleanly without signed overflow");
			Assert::AreEqual<uint64_t>(0ull,
				MagewellBackend::MissedFramesBetween(500000LL, 500000LL, kPeriod60, 60ull),
				L"equal timestamps report 0 missed frames");
			Assert::AreEqual<uint64_t>(0ull,
				MagewellBackend::MissedFramesBetween(500000LL, 100000LL, kPeriod60, 60ull),
				L"backwards timestamps report 0 missed frames");
			Assert::AreEqual<uint64_t>(0ull,
				MagewellBackend::MissedFramesBetween(-100000LL, 300000LL, 0u, 60ull),
				L"zero framePeriod100ns reports 0 missed frames");
			Assert::AreEqual<uint64_t>(0ull,
				MagewellBackend::MissedFramesBetween(-80000LL, 100000LL, kPeriod60, 60ull),
				L"single-period cross-zero step with sub-half-period jitter reports 0 missed frames");
		}
	};
}
