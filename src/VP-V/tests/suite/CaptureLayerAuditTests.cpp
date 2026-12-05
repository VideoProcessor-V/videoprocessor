#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/input/signal/DisplayModeRateLog.h>
#include <VP-V/modules/input/capture/VpvDeckLinkTranslate.h>
#include <VP-V/modules/input/capture/MagewellCapturePolicy.h>

#include <blackmagic_decklink/BlackMagicDeckLinkTranslate.h>
#include <magewell/MagewellBackend.h>
#ifndef VP_NO_MAGEWELL
#include <magewell/MagewellCaptureDevice.h>
#endif
#include <DebugLog.h>
#include <DisplayMode.h>
#include <VideoFrameEncoding.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// P-LOST A11 (owner Q1 a, tripwire): Bill's EOTF policy filters reserved DeckLink EOTF values before
// TranslateEOTF. Source scan of Bill's capture device; no edit to Bill's file.
namespace CaptureLayerAuditEotfScan
{
	std::string RepoRoot()
	{
		std::string path = __FILE__;
		std::replace(path.begin(), path.end(), '/', '\\');
		path.resize(path.rfind("\\src\\") + 1);
		return path;
	}

	std::string ReadSource(const std::string& relative)
	{
		std::ifstream file(RepoRoot() + relative, std::ios::binary);
		return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	}

	// Code lines (// comments removed) of the text.
	std::vector<std::string> CodeLines(const std::string& text)
	{
		std::vector<std::string> lines;
		size_t begin = 0;
		while (begin < text.size())
		{
			size_t end = text.find('\n', begin);
			if (end == std::string::npos)
				end = text.size();
			std::string line = text.substr(begin, end - begin);
			begin = end + 1;
			const size_t comment = line.find("//");
			if (comment != std::string::npos)
				line.resize(comment);
			lines.push_back(line);
		}
		return lines;
	}

	// Empty when every TranslateEOTF( call reads m_videoEotf and every m_videoEotf assignment takes
	// BlackMagicDeckLinkEotfPolicy::Observe(...).next.acceptedValue (or the reset to BMD_EOTF_INVALID);
	// else the first offending line.
	std::string EotfViolation(const std::string& text, size_t& translateCalls, size_t& policyAssignments)
	{
		translateCalls = 0;
		policyAssignments = 0;
		const std::vector<std::string> lines = CodeLines(text);
		bool observed = false;
		for (const std::string& line : lines)
		{
			if (line.find("BlackMagicDeckLinkEotfPolicy::Observe(") != std::string::npos)
				observed = true;
			if (line.find("TranslateEOTF(") != std::string::npos)
			{
				++translateCalls;
				if (line.find("TranslateEOTF(m_videoEotf)") == std::string::npos)
					return line;
			}
			const size_t at = line.find("m_videoEotf =");
			if (at == std::string::npos || line.find("m_videoEotf ==") != std::string::npos)
				continue;
			if (line.find("m_videoEotf = BMD_EOTF_INVALID;") != std::string::npos)
				continue;
			if (!observed || line.find(".next.acceptedValue;") == std::string::npos)
				return line;
			++policyAssignments;
		}
		return std::string();
	}
}

// Audit 2026-10-16 (capture-card readiness): CPU checks for the capture-layer
// fixes - DeckLink mode table rates (DCI 29.97 = 30000/1001, DCI 60 present),
// modes missing from the table built from the card's own description, the
// shared refresh-rate policy, NanosecondsPerFrame, bits-per-pixel coverage,
// Magewell HDR primaries ordered by chromaticity and missed frames counted
// from frame timestamps.
namespace VideoProcessorTest
{
	TEST_CLASS(CaptureLayerAuditTests)
	{
	public:

		TEST_METHOD(DeckLinkDci2997IsThirtyThousandOver1001)
		{
			const DisplayModeSharedPtr mode = TranslateDeckLinkDisplayMode(bmdMode4kDCI2997, 0, 0, 0, 0, bmdProgressiveFrame);
			Assert::AreEqual(4096U, mode->FrameWidth());
			Assert::AreEqual(2160U, mode->FrameHeight());
			Assert::AreEqual(30000U, mode->TimeScale());
			Assert::AreEqual(1001U, mode->FrameDuration());
			Assert::AreEqual(30000.0 / 1001.0, mode->RefreshRateHz(), 1e-9);
		}

		TEST_METHOD(DeckLinkDci60IsInTheTable)
		{
			const DisplayModeSharedPtr mode = TranslateDeckLinkDisplayMode(bmdMode4kDCI60, 0, 0, 0, 0, bmdProgressiveFrame);
			Assert::AreEqual(4096U, mode->FrameWidth());
			Assert::AreEqual(60000U, mode->TimeScale());
			Assert::AreEqual(1000U, mode->FrameDuration());
			Assert::IsFalse(mode->IsInterlaced());
		}

		TEST_METHOD(DeckLinkTableRatesMatchTheirModeNames)
		{
			struct Expected { BMDDisplayMode mode; double hz; };
			const Expected expected[] = {
				{ bmdModeHD1080p2398, 24000.0 / 1001.0 }, { bmdModeHD1080p24, 24.0 },
				{ bmdModeHD1080p25, 25.0 }, { bmdModeHD1080p2997, 30000.0 / 1001.0 },
				{ bmdModeHD1080p30, 30.0 }, { bmdModeHD1080p50, 50.0 },
				{ bmdModeHD1080p5994, 60000.0 / 1001.0 }, { bmdModeHD1080p6000, 60.0 },
				{ bmdModeHD1080i50, 25.0 }, { bmdModeHD1080i5994, 30000.0 / 1001.0 },
				{ bmdMode4K2160p2398, 24000.0 / 1001.0 }, { bmdMode4K2160p2997, 30000.0 / 1001.0 },
				{ bmdMode4K2160p5994, 60000.0 / 1001.0 }, { bmdMode4K2160p60, 60.0 },
				{ bmdMode4kDCI2398, 24000.0 / 1001.0 }, { bmdMode4kDCI24, 24.0 },
				{ bmdMode4kDCI2997, 30000.0 / 1001.0 }, { bmdMode4kDCI30, 30.0 },
				{ bmdMode4kDCI5994, 60000.0 / 1001.0 }, { bmdMode4kDCI60, 60.0 },
				{ bmdMode4K2160p11988, 120000.0 / 1001.0 }, { bmdMode4K2160p120, 120.0 },
			};
			for (const auto& e : expected)
			{
				BMDTimeValue duration = 0;
				BMDTimeScale scale = 0;
				Assert::IsTrue(DeckLinkModeTableFrameRate(e.mode, duration, scale));
				Assert::AreEqual(e.hz, (double)scale / (double)duration, 1e-9);
				Assert::AreEqual(e.hz, TranslateDeckLinkDisplayMode(e.mode, 0, 0, 0, 0, bmdProgressiveFrame)->RefreshRateHz(), 1e-9);
			}
		}

		TEST_METHOD(DeckLinkModeMissingFromTableIsBuiltFromTheCard)
		{
			const BMDDisplayMode unknown = static_cast<BMDDisplayMode>(0x7a7a7a7a);
			BMDTimeValue duration = 0;
			BMDTimeScale scale = 0;
			Assert::IsFalse(DeckLinkModeTableFrameRate(unknown, duration, scale));
			Assert::ExpectException<std::runtime_error>([&]() { Translate(unknown); });

			const DisplayModeSharedPtr progressive = TranslateDeckLinkDisplayMode(
				unknown, 5120, 2160, 1001, 60000, bmdProgressiveFrame);
			Assert::AreEqual(5120U, progressive->FrameWidth());
			Assert::AreEqual(2160U, progressive->FrameHeight());
			Assert::AreEqual(60000.0 / 1001.0, progressive->RefreshRateHz(), 1e-9);
			Assert::IsFalse(progressive->IsInterlaced());

			const DisplayModeSharedPtr interlaced = TranslateDeckLinkDisplayMode(
				unknown, 1920, 1080, 1000, 25000, bmdUpperFieldFirst);
			Assert::IsTrue(interlaced->IsInterlaced());
			Assert::IsTrue(interlaced->FirstFieldOrder() == DisplayMode::FieldOrder::TopFirst);
			Assert::AreEqual(25.0, interlaced->RefreshRateHz(), 1e-9);
		}

		TEST_METHOD(DeckLinkModeMissingFromTableWithoutRateIsRejected)
		{
			const BMDDisplayMode unknown = static_cast<BMDDisplayMode>(0x7a7a7a7a);
			Assert::ExpectException<std::runtime_error>([&]() {
				TranslateDeckLinkDisplayMode(unknown, 1920, 1080, 0, 0, bmdProgressiveFrame);
			});
			Assert::ExpectException<std::runtime_error>([&]() {
				TranslateDeckLinkDisplayMode(unknown, 0, 1080, 1000, 60000, bmdProgressiveFrame);
			});
		}

		TEST_METHOD(DeckLinkTableStaysAuthoritativeForKnownModes)
		{
			// The card's own (here deliberately different) description does not
			// override the exact table rational for a known mode.
			const DisplayModeSharedPtr mode = TranslateDeckLinkDisplayMode(
				bmdMode4kDCI2997, 4096, 2160, 1000, 30000, bmdProgressiveFrame);
			Assert::AreEqual(1001U, mode->FrameDuration());
			Assert::AreEqual(30000U, mode->TimeScale());
		}

		TEST_METHOD(RefreshPolicyAcceptsTenTo240Hz)
		{
			Assert::IsTrue(Vpv::DisplayModePolicy::IsRefreshRateSupported(10.0));
			Assert::IsTrue(Vpv::DisplayModePolicy::IsRefreshRateSupported(23.976));
			Assert::IsTrue(Vpv::DisplayModePolicy::IsRefreshRateSupported(144.0));
			Assert::IsTrue(Vpv::DisplayModePolicy::IsRefreshRateSupported(240.0));
			Assert::IsFalse(Vpv::DisplayModePolicy::IsRefreshRateSupported(9.9));
			Assert::IsFalse(Vpv::DisplayModePolicy::IsRefreshRateSupported(240.1));

			Assert::IsFalse(Vpv::DisplayModePolicy::IsRefreshRateUnusual(24000.0 / 1001.0));
			Assert::IsFalse(Vpv::DisplayModePolicy::IsRefreshRateUnusual(60.0));
			Assert::IsFalse(Vpv::DisplayModePolicy::IsRefreshRateUnusual(120000.0 / 1001.0));
			Assert::IsFalse(Vpv::DisplayModePolicy::IsRefreshRateUnusual(120.0));
			Assert::IsTrue(Vpv::DisplayModePolicy::IsRefreshRateUnusual(15.0));
			Assert::IsTrue(Vpv::DisplayModePolicy::IsRefreshRateUnusual(144.0));
			Assert::IsTrue(Vpv::DisplayModePolicy::IsRefreshRateUnusual(240.0));
		}

		TEST_METHOD(DisplayModeConstructorFollowsRefreshPolicy)
		{
			// Formerly rejected (outside 23-120 Hz), now accepted.
			DisplayMode hz144(1920, 1080, false, 144000, 1000);
			DisplayMode hz240(1920, 1080, false, 240000, 1000);
			DisplayMode hz15(1920, 1080, false, 15000, 1000);
			Assert::AreEqual(240.0, hz240.RefreshRateHz(), 1e-9);
			Assert::AreEqual(144.0, hz144.RefreshRateHz(), 1e-9);
			Assert::AreEqual(15.0, hz15.RefreshRateHz(), 1e-9);
			// Magewell timebase (100ns ticks).
			DisplayMode magewell2398(3840, 2160, false, 10000000, 417083);
			Assert::AreEqual(23.976, magewell2398.RefreshRateHz(), 1e-3);

			Assert::ExpectException<std::runtime_error>([]() {
				DisplayMode tooSlow(1920, 1080, false, 9000, 1000);
			});
			Assert::ExpectException<std::runtime_error>([]() {
				DisplayMode tooFast(1920, 1080, false, 300000, 1000);
			});
		}

		TEST_METHOD(NanosecondsPerFrameReturnsTheRoundedPeriod)
		{
			Assert::AreEqual<uint64_t>(41708333ULL,
				Vpv::DisplayModePolicy::NanosecondsPerFrame(DisplayMode(1920, 1080, false, 24000, 1001)));
			Assert::AreEqual<uint64_t>(16666667ULL,
				Vpv::DisplayModePolicy::NanosecondsPerFrame(DisplayMode(1920, 1080, false, 60000, 1000)));
			Assert::AreEqual<uint64_t>(40000000ULL,
				Vpv::DisplayModePolicy::NanosecondsPerFrame(DisplayMode(1920, 1080, true, 25000, 1000)));
			Assert::AreEqual<uint64_t>(41708300ULL,
				Vpv::DisplayModePolicy::NanosecondsPerFrame(DisplayMode(3840, 2160, false, 10000000, 417083)));
		}

		TEST_METHOD(BitsPerPixelCoversEveryDeckLinkRgbPacking)
		{
			Assert::AreEqual(30U, VideoFrameEncodingBitsPerPixel(VideoFrameEncoding::R210));
			Assert::AreEqual(30U, VideoFrameEncodingBitsPerPixel(VideoFrameEncoding::R10b));
			Assert::AreEqual(30U, VideoFrameEncodingBitsPerPixel(VideoFrameEncoding::R10l));
			Assert::AreEqual(36U, VideoFrameEncodingBitsPerPixel(VideoFrameEncoding::R12B));
			Assert::AreEqual(36U, VideoFrameEncodingBitsPerPixel(VideoFrameEncoding::R12L));
			Assert::AreEqual(32U, VideoFrameEncodingBitsPerPixel(VideoFrameEncoding::ARGB_8BIT));
		}

#ifndef VP_NO_MAGEWELL  // Magewell device helpers (CI builds without the SDK skip them)
		TEST_METHOD(HdrPrimariesAreOrderedByChromaticity)
		{
			// BT.2020 primaries: R(0.708,0.292) G(0.170,0.797) B(0.131,0.046).
			const double rx = 0.708, ry = 0.292, gx = 0.170, gy = 0.797, bx = 0.131, by = 0.046;
			const double px[3][2] = { { rx, ry }, { gx, gy }, { bx, by } };
			// Every wire order (R,G,B / G,B,R as ST 2086 commonly sends / ...).
			const int orders[6][3] = {
				{ 0, 1, 2 }, { 1, 2, 0 }, { 2, 0, 1 }, { 0, 2, 1 }, { 1, 0, 2 }, { 2, 1, 0 } };
			for (const auto& order : orders)
			{
				double x[3], y[3];
				for (int slot = 0; slot < 3; ++slot)
				{
					x[slot] = px[order[slot]][0];
					y[slot] = px[order[slot]][1];
				}
				int red = -1, green = -1, blue = -1;
				MagewellBackend::OrderPrimariesByChromaticity(x, y, red, green, blue);
				Assert::AreEqual(rx, x[red], 1e-12);
				Assert::AreEqual(ry, y[red], 1e-12);
				Assert::AreEqual(gx, x[green], 1e-12);
				Assert::AreEqual(gy, y[green], 1e-12);
				Assert::AreEqual(bx, x[blue], 1e-12);
				Assert::AreEqual(by, y[blue], 1e-12);
			}

			// DCI-P3 in G,B,R wire order: R(0.680,0.320) G(0.265,0.690) B(0.150,0.060).
			const double x[3] = { 0.265, 0.150, 0.680 };
			const double y[3] = { 0.690, 0.060, 0.320 };
			int red = -1, green = -1, blue = -1;
			MagewellBackend::OrderPrimariesByChromaticity(x, y, red, green, blue);
			Assert::AreEqual(2, red);
			Assert::AreEqual(0, green);
			Assert::AreEqual(1, blue);

			// Degenerate (all zero) keeps the wire order and distinct indices.
			const double zero[3] = { 0.0, 0.0, 0.0 };
			MagewellBackend::OrderPrimariesByChromaticity(zero, zero, red, green, blue);
			Assert::AreEqual(0, red);
			Assert::AreEqual(1, green);
			Assert::AreEqual(2, blue);
		}

		TEST_METHOD(MagewellMissedFramesCountedFromTimestamps)
		{
			const uint32_t period = 166833;  // 59.94 Hz in 100ns ticks
			Assert::AreEqual<uint64_t>(0, MagewellBackend::MissedFramesBetween(1000, 1000 + period, period));
			Assert::AreEqual<uint64_t>(1, MagewellBackend::MissedFramesBetween(1000, 1000 + 2 * period, period));
			Assert::AreEqual<uint64_t>(3, MagewellBackend::MissedFramesBetween(1000, 1000 + 4 * period, period));
			// Jitter below half a period does not count.
			Assert::AreEqual<uint64_t>(0, MagewellBackend::MissedFramesBetween(1000, 1000 + period + period / 3, period));
			Assert::AreEqual<uint64_t>(1, MagewellBackend::MissedFramesBetween(1000, 1000 + 2 * period - period / 3, period));
			// Repeated, older, unknown period or discontinuity: nothing counted.
			Assert::AreEqual<uint64_t>(0, MagewellBackend::MissedFramesBetween(5000, 5000, period));
			Assert::AreEqual<uint64_t>(0, MagewellBackend::MissedFramesBetween(5000, 4000, period));
			Assert::AreEqual<uint64_t>(0, MagewellBackend::MissedFramesBetween(1000, 1000 + 4 * period, 0));
			Assert::AreEqual<uint64_t>(0, MagewellBackend::MissedFramesBetween(0, 2000LL * period, period));
		}
#endif

		// W5-1c / P-07 (Owner Ruling #2, 2026-11-24): g_magewellRecoverFaults static-initializes to false so Original pathway
		// never recovers internally before settings apply, while VP-V enables it via SetRecoverFaults(true).
		TEST_METHOD(MagewellRecoverFaultsDefaultsFalseOnOriginalAndTogglesCleanlyOnVpv)
		{
			static std::mutex s_logMutex;
			static std::vector<std::string> s_logs;
			auto sink = [](const char* msg) {
				std::lock_guard<std::mutex> lk(s_logMutex);
				s_logs.emplace_back(msg ? msg : "");
			};
			struct RestoreGuard
			{
				bool initial;
				bool initialOriginalPathway;
				bool initialFaultRecoveryDisabled;
				RestoreGuard()
					: initial(MagewellBackend::RecoverFaults())
					, initialOriginalPathway(MagewellBackend::OriginalPathway())
					, initialFaultRecoveryDisabled(MagewellBackend::IsFaultRecoveryDisabled()) {}
				~RestoreGuard()
				{
					DebugLog::SetExternalSink(nullptr);
					MagewellBackend::SetRecoverFaults(initial);
					MagewellBackend::SetOriginalPathway(initialOriginalPathway);
					MagewellBackend::SetFaultRecoveryDisabled(initialFaultRecoveryDisabled);
				}
			} restore;

			// 1. P-07 static initialization contract: process-startup default MUST be false (Original == Bill).
			Assert::IsFalse(restore.initial, L"P-07: g_magewellRecoverFaults must static-initialize to false");
			Assert::IsFalse(MagewellBackend::RecoverFaults());

			{
				std::lock_guard<std::mutex> lk(s_logMutex);
				s_logs.clear();
			}
			DebugLog::SetExternalSink(sink);

			// 2. Idempotent false -> false on Original emits zero log churn.
			MagewellBackend::SetRecoverFaults(false);
			{
				std::lock_guard<std::mutex> lk(s_logMutex);
				Assert::IsTrue(s_logs.empty(), L"Idempotent SetRecoverFaults(false) must not emit duplicate log lines");
			}

			// 3. Same-API opposing control (VP-V pathway applies magewell_recover_faults = true): flips true & logs once.
			MagewellBackend::SetRecoverFaults(true);
			Assert::IsTrue(MagewellBackend::RecoverFaults());
			MagewellBackend::SetRecoverFaults(true);
			{
				std::lock_guard<std::mutex> lk(s_logMutex);
				Assert::AreEqual<size_t>(1, s_logs.size(), L"Transition false -> true logs once and suppresses repeat true");
				Assert::IsTrue(s_logs[0].find("restart the device internally") != std::string::npos);
			}

			// 4. Switch back VP-V -> Original: flips false & logs manual-restart policy once.
			MagewellBackend::SetRecoverFaults(false);
			Assert::IsFalse(MagewellBackend::RecoverFaults());
			{
				std::lock_guard<std::mutex> lk(s_logMutex);
				Assert::AreEqual<size_t>(2, s_logs.size());
				Assert::IsTrue(s_logs[1].find("end capture (restart required)") != std::string::npos);
			}

			// 5. Pathway gate negative/positive control: Original pathway keeps IsFaultRecoveryDisabled() false.
			MagewellBackend::SetOriginalPathway(true);
			MagewellBackend::SetFaultRecoveryDisabled(true);
			Assert::IsFalse(MagewellBackend::IsFaultRecoveryDisabled(),
				L"Original pathway must keep fault-recovery disable flag gated off");
			MagewellBackend::SetOriginalPathway(false);
			Assert::IsTrue(MagewellBackend::IsFaultRecoveryDisabled(),
				L"VP-V pathway honors explicit fault-recovery disable flag");
		}

		// P-LOST A11 tripwire: the only TranslateEOTF( call in Bill's DeckLink capture device reads
		// m_videoEotf, which takes values only from BlackMagicDeckLinkEotfPolicy::Observe (reserved
		// EOTF 4-7 never reach TranslateEOTF, which throws for them).
		TEST_METHOD(DeckLinkReservedEotfIsFilteredBeforeTranslate)
		{
			using namespace CaptureLayerAuditEotfScan;
			const std::string text = ReadSource("src\\VideoProcessor-Lib\\blackmagic_decklink\\BlackMagicDeckLinkCaptureDevice.cpp");
			Assert::IsFalse(text.empty(), L"BlackMagicDeckLinkCaptureDevice.cpp is readable from the repository root");
			size_t calls = 0;
			size_t assignments = 0;
			const std::string violation = EotfViolation(text, calls, assignments);
			Assert::IsTrue(violation.empty(), std::wstring(violation.begin(), violation.end()).c_str());
			Assert::AreEqual(size_t{ 1 }, calls, L"exactly one TranslateEOTF( call");
			Assert::AreEqual(size_t{ 1 }, assignments, L"m_videoEotf is assigned from the policy once");

			// Negative control: a doctored copy with a direct assignment of the raw metadata value.
			std::string doctored = text;
			const size_t at = doctored.find("m_videoEotf = eotf.next.acceptedValue;");
			Assert::IsTrue(at != std::string::npos);
			doctored.replace(at, std::string("m_videoEotf = eotf.next.acceptedValue;").size(), "m_videoEotf = intValue;");
			Assert::IsFalse(EotfViolation(doctored, calls, assignments).empty(), L"a direct assignment is caught");
			// Negative control: a second call that translates the raw value.
			const std::string raw = "\t\tvideoState->eotf = TranslateEOTF(intValue);\n";
			Assert::IsFalse(EotfViolation(raw, calls, assignments).empty(), L"a raw TranslateEOTF call is caught");
			// Contrast: the reset to BMD_EOTF_INVALID and a comparison are not assignments from the card.
			const std::string reset = "\tm_videoEotf = BMD_EOTF_INVALID;\n\tif (m_videoEotf == BMD_EOTF_INVALID) {}\n";
			Assert::IsTrue(EotfViolation(reset, calls, assignments).empty());
		}
	};
}
