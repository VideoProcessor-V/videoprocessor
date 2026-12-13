// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave A T-A5 Independent Red Team CPU tests for Output-Depth Auto-Match
// (Blueprint 3 Section 3.5: HdmiLinkDepthQuery.h, OutputDepthPolicy.h,
// DisplayProfile.h, VpvRenderParameters.h, SigmaDeltaDomain.h).
// Built without the test project's precompiled header.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "CppUnitTest.h"

#include <VP-V/core/lib/DisplayProfile.h>
#include <VP-V/modules/colour/VpvRenderParameters.h>
#include <VP-V/modules/output/dither/HdmiLinkDepthQuery.h>
#include <VP-V/modules/output/dither/OutputDepthPolicy.h>
#include <VP-V/modules/output/dither/SigmaDeltaDomain.h>

#include <cstdint>
#include <map>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace OutputDepthPolicyTestsNs
{
	using OutputDepthPolicy::CachedLinkDepthQuery;
	using OutputDepthPolicy::ILinkDepthBackend;
	using OutputDepthPolicy::LinkDepthQueryStatus;
	using OutputDepthPolicy::LinkDepthResult;
	using OutputDepthPolicy::MapNvBpcToBits;
	using OutputDepthPolicy::NvBpcCode;
	using OutputDepthPolicy::OutputDepthDecision;
	using OutputDepthPolicy::OutputDepthMode;
	using OutputDepthPolicy::ParseMode;
	using OutputDepthPolicy::Resolve;

	namespace
	{
		class FakeLinkDepthBackend final : public ILinkDepthBackend
		{
		public:
			LinkDepthResult defaultResult{};
			std::map<HMONITOR, LinkDepthResult> perMonitor;
			uint64_t calls = 0;

			LinkDepthResult QueryLinkDepth(HMONITOR monitor) override
			{
				++calls;
				const auto it = perMonitor.find(monitor);
				if (it != perMonitor.end())
					return it->second;
				return defaultResult;
			}
		};

		LinkDepthResult MakeOkLink(NvBpcCode bpc, const char* displayName = "\\\\.\\DISPLAY1")
		{
			LinkDepthResult r;
			r.status = LinkDepthQueryStatus::Ok;
			r.rawNvBpc = static_cast<int>(bpc);
			r.linkBpc = MapNvBpcToBits(bpc);
			r.nvapiStatus = 0;
			r.displayName = displayName ? displayName : "";
			return r;
		}

		LinkDepthResult MakeFailedLink(
			LinkDepthQueryStatus status,
			int nvapiStatus,
			const char* errorDetail,
			NvBpcCode rawBpc = NvBpcCode::Default)
		{
			LinkDepthResult r;
			r.status = status;
			r.rawNvBpc = static_cast<int>(rawBpc);
			r.linkBpc = 0;
			r.nvapiStatus = nvapiStatus;
			r.displayName = "\\\\.\\DISPLAY1";
			r.errorDetail = errorDetail ? errorDetail : "";
			return r;
		}

		pl_color_repr MakeSwapchainRepr(int sampleDepth, pl_color_levels levels = PL_COLOR_LEVELS_LIMITED)
		{
			pl_color_repr repr{};
			repr.sys = PL_COLOR_SYSTEM_RGB;
			repr.levels = levels;
			repr.bits.sample_depth = sampleDepth;
			repr.bits.color_depth = sampleDepth;
			repr.bits.bit_shift = 0;
			return repr;
		}

		bool Contains(const std::string& haystack, const char* needle)
		{
			return haystack.find(needle) != std::string::npos;
		}
	}

	TEST_CLASS(OutputDepthPolicyTests)
	{
	public:
		// Blueprint 3.5 #1: 8-bit HDMI link on a 10-bit swapchain auto-matches to 8-bit,
		// sets color_depth = 8 / bit_shift = 2, selects SigmaDeltaDomain::Limits(8),
		// and updates DisplayProfile; negative control proves swapchain-only / legacy
		// ApplyDisplayBitDepthOverride("auto") stays mismatched at 10-bit.
		TEST_METHOD(AutoMatches8BitLinkOn10BitSwapchain)
		{
			Assert::AreEqual(8, MapNvBpcToBits(NvBpcCode::Bpc8), L"NV_BPC_8 must map to 8 bits");

			const HMONITOR fakeMonitor = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1001));
			FakeLinkDepthBackend fake;
			fake.perMonitor[fakeMonitor] = MakeOkLink(NvBpcCode::Bpc8, "\\\\.\\DISPLAY1");

			CachedLinkDepthQuery cached(&fake);
			const LinkDepthResult link = cached.Query(fakeMonitor);
			Assert::IsTrue(link.HasValidLinkDepth(), L"Fake 8-bit link must be valid");
			Assert::AreEqual(8, link.linkBpc);
			Assert::AreEqual(static_cast<int>(LinkDepthQueryStatus::Ok), static_cast<int>(link.status));

			const OutputDepthDecision decision = Resolve(OutputDepthMode::Auto, link, 10, false);
			Assert::AreEqual(8, decision.effectiveColorDepth, L"Auto on 8-bit link + 10-bit swapchain must target 8-bit");
			Assert::AreEqual(8, decision.linkBitDepth);
			Assert::IsTrue(decision.autoMatched, L"Auto match flag must be set");
			Assert::IsFalse(decision.cappedToSwapchain, L"8-bit link fits inside 10-bit swapchain without capping");
			Assert::IsFalse(decision.quantizationBypassedForFloat);
			Assert::IsFalse(decision.hasMismatchNotice, L"Auto-matched link must not emit a mismatch warning");
			Assert::IsTrue(decision.mismatchNotice.empty());
			Assert::IsFalse(decision.hasQueryNotice, L"Successful 8-bit query must not emit a query notice");
			Assert::IsTrue(decision.queryNotice.empty());
			Assert::IsTrue(Contains(decision.statusLine, "auto-matched 8-bit HDMI link"),
				L"Status line must state 8-bit auto-match");
			Assert::IsTrue(Contains(decision.statusLine, "10-bit swapchain"),
				L"Status line must name the 10-bit swapchain container");

			// Apply to a 10-bit limited RGB swapchain representation and verify SigmaDeltaDomain.
			pl_color_repr matchedRepr = MakeSwapchainRepr(10, PL_COLOR_LEVELS_LIMITED);
			Vpv::RenderParameters::ApplyResolvedOutputDepth(decision.effectiveColorDepth, matchedRepr);
			Assert::AreEqual(10, matchedRepr.bits.sample_depth);
			Assert::AreEqual(8, matchedRepr.bits.color_depth, L"ApplyResolvedOutputDepth must set color_depth = 8");
			Assert::AreEqual(2, matchedRepr.bits.bit_shift, L"ApplyResolvedOutputDepth must set MSB bit_shift = 2");

			const SigmaDeltaDomain::Domain matchedDomain = SigmaDeltaDomain::FromTarget(matchedRepr);
			Assert::IsTrue(matchedDomain.supported, L"8-bit colour on 10-bit swapchain must be supported");
			Assert::AreEqual(10, matchedDomain.sample);
			Assert::AreEqual(8, matchedDomain.color);
			Assert::IsFalse(matchedDomain.full);

			const SigmaDeltaDomain::CodeLimits limits8 = SigmaDeltaDomain::Limits(matchedDomain.color, matchedDomain.full);
			const SigmaDeltaDomain::CodeLimits expected8 = SigmaDeltaDomain::Limits(8, false);
			Assert::AreEqual(expected8.min, limits8.min);
			Assert::AreEqual(expected8.max, limits8.max);
			Assert::AreEqual(expected8.black, limits8.black);
			Assert::AreEqual(1.0, limits8.min);
			Assert::AreEqual(254.0, limits8.max);
			Assert::AreEqual(16.0, limits8.black);

			// DisplayProfile captures queried + resolved auto-matched depth.
			DisplayProfileRendererSettings dpSettings;
			dpSettings.displayBitDepth = "auto";
			dpSettings.queriedLinkBitDepth = decision.linkBitDepth;
			dpSettings.resolvedEffectiveBitDepth = decision.effectiveColorDepth;
			dpSettings.linkDepthAutoMatched = decision.autoMatched;
			const DisplayProfile matchedProfile = DisplayProfiles::FromRendererSettings(dpSettings);
			Assert::AreEqual(8, matchedProfile.linkBitDepth);
			Assert::AreEqual(8, matchedProfile.queriedLinkBitDepth);
			Assert::IsTrue(matchedProfile.linkDepthAutoMatched);

			// In-test negative control (Rule 3): exact same 10-bit swapchain representation WITHOUT
			// output-depth auto-match (legacy ApplyDisplayBitDepthOverride("auto") / swapchain-only)
			// stays at 10-bit color_depth and selects 10-bit SigmaDeltaDomain limits (mismatched to the 8-bit link).
			pl_color_repr unmatchedRepr = MakeSwapchainRepr(10, PL_COLOR_LEVELS_LIMITED);
			Vpv::RenderParameters::ApplyDisplayBitDepthOverride("auto", unmatchedRepr);
			Assert::AreEqual(10, unmatchedRepr.bits.color_depth,
				L"Negative control: legacy auto override leaves 10-bit swapchain at color_depth == 10");
			Assert::AreEqual(0, unmatchedRepr.bits.bit_shift);
			const SigmaDeltaDomain::Domain unmatchedDomain = SigmaDeltaDomain::FromTarget(unmatchedRepr);
			Assert::AreEqual(10, unmatchedDomain.color,
				L"Negative control: unmatched swapchain selects 10-bit sigma-delta domain, not 8-bit");
			const SigmaDeltaDomain::CodeLimits unmatchedLimits =
				SigmaDeltaDomain::Limits(unmatchedDomain.color, unmatchedDomain.full);
			Assert::AreNotEqual(expected8.max, unmatchedLimits.max,
				L"Negative control: unmatched 10-bit limits must differ from 8-bit Limits(8)");
			Assert::AreEqual(1019.0, unmatchedLimits.max);

			DisplayProfileRendererSettings baselineDpSettings;
			baselineDpSettings.displayBitDepth = "auto";
			const DisplayProfile baselineProfile = DisplayProfiles::FromRendererSettings(baselineDpSettings);
			Assert::AreEqual(0, baselineProfile.linkBitDepth,
				L"Negative control: legacy auto DisplayProfile leaves linkBitDepth unset (0)");
			Assert::IsFalse(baselineProfile.linkDepthAutoMatched);
		}

		// Blueprint 3.5 #2: NV_BPC_10 matches 10-bit; NV_BPC_12 caps visibly to 10-bit swapchain;
		// NV_BPC_6 is refused visibly for sigma-delta and follows swapchain depth.
		TEST_METHOD(AutoMatches10BitAndCaps12BitToSwapchain)
		{
			Assert::AreEqual(6, MapNvBpcToBits(NvBpcCode::Bpc6));
			Assert::AreEqual(10, MapNvBpcToBits(NvBpcCode::Bpc10));
			Assert::AreEqual(12, MapNvBpcToBits(NvBpcCode::Bpc12));
			Assert::AreEqual(16, MapNvBpcToBits(NvBpcCode::Bpc16));
			Assert::AreEqual(12, DisplayProfiles::ParseLinkBitDepth("12"),
				L"DisplayProfiles::ParseLinkBitDepth must support 12");

			// Case A: NV_BPC_10 on 10-bit swapchain -> 10-bit auto-matched, not capped.
			const LinkDepthResult link10 = MakeOkLink(NvBpcCode::Bpc10);
			const OutputDepthDecision dec10 = Resolve(OutputDepthMode::Auto, link10, 10, false);
			Assert::AreEqual(10, dec10.effectiveColorDepth);
			Assert::AreEqual(10, dec10.linkBitDepth);
			Assert::IsTrue(dec10.autoMatched);
			Assert::IsFalse(dec10.cappedToSwapchain);
			Assert::IsFalse(dec10.hasMismatchNotice);
			Assert::IsFalse(dec10.hasQueryNotice);
			Assert::IsTrue(Contains(dec10.statusLine, "auto-matched 10-bit HDMI link"));

			pl_color_repr repr10 = MakeSwapchainRepr(10, PL_COLOR_LEVELS_LIMITED);
			Vpv::RenderParameters::ApplyResolvedOutputDepth(dec10.effectiveColorDepth, repr10);
			Assert::AreEqual(10, repr10.bits.color_depth);
			Assert::AreEqual(0, repr10.bits.bit_shift);
			Assert::IsTrue(SigmaDeltaDomain::FromTarget(repr10).supported);

			// Case B: NV_BPC_12 on 10-bit swapchain -> capped to 10-bit with explicit status note.
			const LinkDepthResult link12 = MakeOkLink(NvBpcCode::Bpc12);
			const OutputDepthDecision dec12 = Resolve(OutputDepthMode::Auto, link12, 10, false);
			Assert::AreEqual(10, dec12.effectiveColorDepth, L"12-bit link on 10-bit swapchain must cap to 10");
			Assert::AreEqual(12, dec12.linkBitDepth, L"Real queried link depth (12) must remain visible");
			Assert::IsTrue(dec12.autoMatched);
			Assert::IsTrue(dec12.cappedToSwapchain, L"cappedToSwapchain must be true when link > swapchain");
			Assert::IsFalse(dec12.hasQueryNotice);
			Assert::IsTrue(Contains(dec12.statusLine, "12-bit"), L"Status must report the 12-bit HDMI link");
			Assert::IsTrue(Contains(dec12.statusLine, "capped"), L"Status must explain the cap");
			Assert::IsTrue(Contains(dec12.statusLine, "10-bit"), L"Status must report the 10-bit swapchain cap");

			// Even if ApplyResolvedOutputDepth is handed 12 directly on a 10-bit container, it enforces d.color <= d.sample.
			pl_color_repr cappedRepr = MakeSwapchainRepr(10, PL_COLOR_LEVELS_LIMITED);
			Vpv::RenderParameters::ApplyResolvedOutputDepth(12, cappedRepr);
			Assert::AreEqual(10, cappedRepr.bits.color_depth);
			Assert::AreEqual(0, cappedRepr.bits.bit_shift);
			Assert::IsTrue(SigmaDeltaDomain::FromTarget(cappedRepr).supported,
				L"Capped 12-on-10 repr must keep SigmaDeltaDomain valid");

			// In-test negative control (Rule 3): uncapped color_depth == 12 on the exact same 10-bit
			// swapchain violates SigmaDeltaDomain::FromTarget's d.color <= d.sample contract!
			pl_color_repr uncappedRepr = MakeSwapchainRepr(10, PL_COLOR_LEVELS_LIMITED);
			uncappedRepr.bits.color_depth = 12;
			Assert::IsFalse(SigmaDeltaDomain::FromTarget(uncappedRepr).supported,
				L"Negative control: uncapped 12-bit color_depth on 10-bit swapchain breaks SigmaDeltaDomain");

			// Case C: NV_BPC_6 refused visibly for sigma-delta and clamped to swapchain depth.
			const LinkDepthResult link6 = MakeOkLink(NvBpcCode::Bpc6);
			const OutputDepthDecision dec6On10 = Resolve(OutputDepthMode::Auto, link6, 10, false);
			Assert::AreEqual(10, dec6On10.effectiveColorDepth,
				L"6-bit link must not pass 6-bit to sigma-delta; must follow 10-bit swapchain");
			Assert::AreEqual(6, dec6On10.linkBitDepth);
			Assert::IsFalse(dec6On10.autoMatched, L"Refused 6-bit link must not claim autoMatched");
			Assert::IsTrue(dec6On10.hasQueryNotice, L"Refusing 6-bit link must emit visible queryNotice");
			Assert::IsFalse(dec6On10.queryNotice.empty());
			Assert::IsTrue(Contains(dec6On10.queryNotice, "6-bit"));
			Assert::IsTrue(Contains(dec6On10.queryNotice, "unsupported"));
			Assert::AreEqual(dec6On10.queryNotice, dec6On10.statusLine);

			const OutputDepthDecision dec6On8 = Resolve(OutputDepthMode::Auto, link6, 8, false);
			Assert::AreEqual(8, dec6On8.effectiveColorDepth,
				L"6-bit link on 8-bit swapchain must follow 8-bit swapchain");
			Assert::IsTrue(dec6On8.hasQueryNotice);
			Assert::IsFalse(dec6On8.autoMatched);

			// Negative control for 6-bit refusal: setting color_depth = 6 directly breaks SigmaDeltaDomain.
			pl_color_repr sixBitRepr = MakeSwapchainRepr(10, PL_COLOR_LEVELS_LIMITED);
			sixBitRepr.bits.color_depth = 6;
			Assert::IsFalse(SigmaDeltaDomain::FromTarget(sixBitRepr).supported,
				L"Negative control: 6-bit color_depth is unsupported by SigmaDeltaDomain");

			// Case D: 10-bit link on 8-bit swapchain also caps visibly to 8-bit.
			const OutputDepthDecision dec10On8 = Resolve(OutputDepthMode::Auto, link10, 8, false);
			Assert::AreEqual(8, dec10On8.effectiveColorDepth);
			Assert::IsTrue(dec10On8.autoMatched);
			Assert::IsTrue(dec10On8.cappedToSwapchain);
			Assert::IsTrue(Contains(dec10On8.statusLine, "10-bit"));
			Assert::IsTrue(Contains(dec10On8.statusLine, "8-bit"));
		}

		// Blueprint 3.5 #3: Manual override disagrees with real link -> applies manual depth AND
		// emits visible mismatchNotice; negative control on exact same 8-bit link with matching
		// manual Bits8 clears mismatchNotice.
		TEST_METHOD(ManualOverrideWarnsOnLinkMismatch)
		{
			bool recognized = false;
			Assert::AreEqual(static_cast<int>(OutputDepthMode::Auto), static_cast<int>(ParseMode("AUTO", &recognized)));
			Assert::IsTrue(recognized);
			Assert::AreEqual(static_cast<int>(OutputDepthMode::Bits8), static_cast<int>(ParseMode("8", &recognized)));
			Assert::IsTrue(recognized);
			Assert::AreEqual(static_cast<int>(OutputDepthMode::Bits10), static_cast<int>(ParseMode("10", &recognized)));
			Assert::IsTrue(recognized);
			Assert::AreEqual(static_cast<int>(OutputDepthMode::Bits12), static_cast<int>(ParseMode("12", &recognized)));
			Assert::IsTrue(recognized);
			Assert::AreEqual(static_cast<int>(OutputDepthMode::Auto), static_cast<int>(ParseMode("9", &recognized)));
			Assert::IsFalse(recognized, L"Unrecognized depth string must report recognized == false");

			const LinkDepthResult link8 = MakeOkLink(NvBpcCode::Bpc8);

			// Mismatch: manual 10-bit on an 8-bit HDMI link (10-bit swapchain).
			const OutputDepthDecision mismatchHigh = Resolve(OutputDepthMode::Bits10, link8, 10, false);
			Assert::AreEqual(10, mismatchHigh.effectiveColorDepth,
				L"Manual Bits10 must still apply 10-bit on 10-bit swapchain");
			Assert::AreEqual(8, mismatchHigh.linkBitDepth);
			Assert::IsFalse(mismatchHigh.autoMatched);
			Assert::IsFalse(mismatchHigh.cappedToSwapchain);
			Assert::IsTrue(mismatchHigh.hasMismatchNotice,
				L"Manual 10-bit on 8-bit link must raise hasMismatchNotice");
			Assert::IsFalse(mismatchHigh.mismatchNotice.empty());
			Assert::IsTrue(Contains(mismatchHigh.mismatchNotice, "10-bit"),
				L"Mismatch notice must state requested 10-bit depth");
			Assert::IsTrue(Contains(mismatchHigh.mismatchNotice, "8-bit"),
				L"Mismatch notice must state actual 8-bit link depth");
			Assert::IsTrue(Contains(mismatchHigh.mismatchNotice, "truncate/dither"),
				L"Mismatch notice must warn that driver may truncate/dither");
			Assert::AreEqual(mismatchHigh.mismatchNotice, mismatchHigh.statusLine);

			pl_color_repr manualRepr = MakeSwapchainRepr(10, PL_COLOR_LEVELS_LIMITED);
			Vpv::RenderParameters::ApplyResolvedOutputDepth(mismatchHigh.effectiveColorDepth, manualRepr);
			Assert::AreEqual(10, manualRepr.bits.color_depth);
			Assert::AreEqual(0, manualRepr.bits.bit_shift);

			// Reverse mismatch: manual 8-bit on a 10-bit HDMI link also warns visibly.
			const LinkDepthResult link10 = MakeOkLink(NvBpcCode::Bpc10);
			const OutputDepthDecision mismatchLow = Resolve(OutputDepthMode::Bits8, link10, 10, false);
			Assert::AreEqual(8, mismatchLow.effectiveColorDepth);
			Assert::IsTrue(mismatchLow.hasMismatchNotice,
				L"Manual 8-bit below 10-bit link must still emit a visible mismatch notice");
			Assert::IsFalse(mismatchLow.mismatchNotice.empty());
			Assert::IsTrue(Contains(mismatchLow.mismatchNotice, "8-bit"));
			Assert::IsTrue(Contains(mismatchLow.mismatchNotice, "10-bit"));

			// Manual 12-bit on a 12-bit link over a 10-bit swapchain caps visibly to 10-bit.
			const LinkDepthResult link12 = MakeOkLink(NvBpcCode::Bpc12);
			const OutputDepthDecision manualCap = Resolve(OutputDepthMode::Bits12, link12, 10, false);
			Assert::AreEqual(10, manualCap.effectiveColorDepth);
			Assert::IsTrue(manualCap.cappedToSwapchain);
			Assert::IsTrue(manualCap.hasMismatchNotice,
				L"Manual depth capped by swapchain container must be visible, never silent");
			Assert::IsFalse(manualCap.mismatchNotice.empty());

			// In-test negative control (Rule 3): on the EXACT SAME 8-bit link and 10-bit swapchain,
			// matching manual Bits8 clears mismatchNotice completely.
			const OutputDepthDecision matched8 = Resolve(OutputDepthMode::Bits8, link8, 10, false);
			Assert::AreEqual(8, matched8.effectiveColorDepth);
			Assert::AreEqual(8, matched8.linkBitDepth);
			Assert::IsFalse(matched8.autoMatched);
			Assert::IsFalse(matched8.cappedToSwapchain);
			Assert::IsFalse(matched8.hasMismatchNotice,
				L"Negative control: matching manual Bits8 on 8-bit link must NOT emit mismatchNotice");
			Assert::IsTrue(matched8.mismatchNotice.empty(),
				L"Negative control: mismatchNotice must be empty when manual depth matches link");
			Assert::IsFalse(matched8.hasQueryNotice);

			const OutputDepthDecision matched10 = Resolve(OutputDepthMode::Bits10, link10, 10, false);
			Assert::AreEqual(10, matched10.effectiveColorDepth);
			Assert::IsFalse(matched10.hasMismatchNotice,
				L"Negative control: matching manual Bits10 on 10-bit link must NOT emit mismatchNotice");
			Assert::IsTrue(matched10.mismatchNotice.empty());
		}

		// Blueprint 3.5 #4: NVAPI unavailable / device-not-found / NV_BPC_DEFAULT / unsupported
		// falls back to swapchain depth AND always surfaces a visible queryNotice (never silent!).
		TEST_METHOD(NvapiUnavailableFallsBackToSwapchainVisibly)
		{
			Assert::AreEqual(0, MapNvBpcToBits(NvBpcCode::Default), L"NV_BPC_DEFAULT must map to 0 (unknown)");
			Assert::AreEqual(0, MapNvBpcToBits(99), L"Unrecognized NV_BPC integer must map to 0 (unknown)");

			struct FailureCase
			{
				LinkDepthQueryStatus status;
				int nvapiStatus;
				const char* detail;
				const char* expectedSubstring;
			};

			const FailureCase cases[] = {
				{ LinkDepthQueryStatus::DeviceNotFound, -6, "NvAPI_Initialize failed: NVAPI_NVIDIA_DEVICE_NOT_FOUND (-6)", "NVAPI_NVIDIA_DEVICE_NOT_FOUND" },
				{ LinkDepthQueryStatus::LibraryUnavailable, -2, "nvapi64.dll not available", "nvapi64.dll not available" },
				{ LinkDepthQueryStatus::UnknownDefault, 0, "driver reported NV_BPC_DEFAULT", "NV_BPC_DEFAULT" },
				{ LinkDepthQueryStatus::Unsupported, -104, "", "color control unsupported" },
				{ LinkDepthQueryStatus::InvalidMonitor, 0, "null monitor handle", "null monitor handle" },
				{ LinkDepthQueryStatus::QueryFailed, -1, "NvAPI_Disp_ColorControl failed (-1)", "NvAPI_Disp_ColorControl failed" },
			};

			const HMONITOR fakeMonitor = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x3003));
			for (const FailureCase& fc : cases)
			{
				FakeLinkDepthBackend fake;
				fake.defaultResult = MakeFailedLink(fc.status, fc.nvapiStatus, fc.detail);
				CachedLinkDepthQuery cached(&fake);
				const LinkDepthResult link = cached.Query(fakeMonitor);
				Assert::IsFalse(link.HasValidLinkDepth(), L"Failure status must not report valid link depth");

				for (const int swapDepth : { 8, 10 })
				{
					const OutputDepthDecision dec = Resolve(OutputDepthMode::Auto, link, swapDepth, false);
					Assert::AreEqual(swapDepth, dec.effectiveColorDepth,
						L"Unavailable query must fall back to swapchain depth");
					Assert::AreEqual(0, dec.linkBitDepth);
					Assert::IsFalse(dec.autoMatched, L"Fallback path must not report autoMatched");
					Assert::IsTrue(dec.hasQueryNotice,
						L"Rule 4: fallback on NVAPI failure must NEVER be silent (hasQueryNotice == true)");
					Assert::IsFalse(dec.queryNotice.empty());
					Assert::IsTrue(Contains(dec.queryNotice, fc.expectedSubstring),
						L"queryNotice must preserve the exact failure reason");
					Assert::IsTrue(Contains(dec.queryNotice, swapDepth == 10 ? "10-bit swapchain" : "8-bit swapchain"),
						L"queryNotice must state the swapchain depth being followed");
					Assert::AreEqual(dec.queryNotice, dec.statusLine);
				}

				// Manual override under unavailable NVAPI still surfaces unverified queryNotice (no silent verification).
				const OutputDepthDecision manualUnverified = Resolve(OutputDepthMode::Bits10, link, 10, false);
				Assert::AreEqual(10, manualUnverified.effectiveColorDepth);
				Assert::IsFalse(manualUnverified.hasMismatchNotice);
				Assert::IsTrue(manualUnverified.hasQueryNotice,
					L"Manual override when NVAPI is unavailable must keep queryNotice visible (unverified)");
				Assert::IsFalse(manualUnverified.queryNotice.empty());
			}

			// Null backend on CachedLinkDepthQuery also fails visibly, never silently.
			CachedLinkDepthQuery noBackend(static_cast<ILinkDepthBackend*>(nullptr));
			const LinkDepthResult noBackendRes = noBackend.Query(fakeMonitor);
			Assert::AreEqual(static_cast<int>(LinkDepthQueryStatus::LibraryUnavailable),
				static_cast<int>(noBackendRes.status));
			Assert::IsFalse(noBackendRes.HasValidLinkDepth());
			Assert::IsFalse(noBackendRes.errorDetail.empty());
			const OutputDepthDecision noBackendDec = Resolve(OutputDepthMode::Auto, noBackendRes, 10, false);
			Assert::AreEqual(10, noBackendDec.effectiveColorDepth);
			Assert::IsTrue(noBackendDec.hasQueryNotice);

			// In-test negative control (Rule 3): on the exact same 10-bit swapchain, a valid Ok 8-bit link
			// does NOT fall back to 10-bit and does NOT raise hasQueryNotice.
			const LinkDepthResult okLink8 = MakeOkLink(NvBpcCode::Bpc8);
			const OutputDepthDecision okDec = Resolve(OutputDepthMode::Auto, okLink8, 10, false);
			Assert::AreEqual(8, okDec.effectiveColorDepth,
				L"Negative control: valid 8-bit link resolves to 8, not 10-bit swapchain fallback");
			Assert::IsFalse(okDec.hasQueryNotice,
				L"Negative control: valid Ok link must not raise hasQueryNotice");
			Assert::IsTrue(okDec.queryNotice.empty());
		}

		// Blueprint 3.5 #5: Floating-point / >= 16-bit surfaces (R16G16B16A16_FLOAT) are NEVER
		// quantized to 8/10/12-bit regardless of Auto/Bits8/Bits10/Bits12 or link depth.
		TEST_METHOD(FloatSurfaceNeverQuantized)
		{
			const LinkDepthResult links[] = {
				MakeOkLink(NvBpcCode::Bpc8),
				MakeOkLink(NvBpcCode::Bpc10),
				MakeOkLink(NvBpcCode::Bpc12),
				MakeFailedLink(LinkDepthQueryStatus::DeviceNotFound, -6, "no NVIDIA device"),
			};
			const OutputDepthMode modes[] = {
				OutputDepthMode::Auto,
				OutputDepthMode::Bits8,
				OutputDepthMode::Bits10,
				OutputDepthMode::Bits12,
			};

			for (const LinkDepthResult& link : links)
			{
				for (const OutputDepthMode mode : modes)
				{
					// FP16 surface with explicit isFloatSurface == true.
					const OutputDepthDecision fp16 = Resolve(mode, link, 16, true);
					Assert::AreEqual(16, fp16.effectiveColorDepth,
						L"FP16 surface must stay at 16-bit regardless of output_depth mode");
					Assert::IsTrue(fp16.quantizationBypassedForFloat,
						L"quantizationBypassedForFloat must be true for FP16 surfaces");
					Assert::IsFalse(fp16.autoMatched);
					Assert::IsFalse(fp16.cappedToSwapchain);
					Assert::IsFalse(fp16.hasMismatchNotice);
					Assert::IsTrue(Contains(fp16.statusLine, "float surface"));
					Assert::IsTrue(Contains(fp16.statusLine, "unquantized"));

					// sample_depth >= 16 triggers float guard even if isFloatSurface flag is false.
					const OutputDepthDecision depth16 = Resolve(mode, link, 16, false);
					Assert::IsTrue(depth16.effectiveColorDepth >= 16);
					Assert::IsTrue(depth16.quantizationBypassedForFloat);

					// isFloatSurface == true protects float surface even if sampleDepth was reported < 16.
					const OutputDepthDecision flaggedFloat = Resolve(mode, link, 0, true);
					Assert::IsTrue(flaggedFloat.effectiveColorDepth >= 16);
					Assert::IsTrue(flaggedFloat.quantizationBypassedForFloat);
				}
			}

			// ApplyResolvedOutputDepth on 16-bit float pl_color_repr preserves color_depth == 16, bit_shift == 0
			// across every requested depth (8, 10, 12, 16), even if color_depth had been lowered earlier.
			for (const int requested : { 8, 10, 12, 16 })
			{
				pl_color_repr floatRepr = MakeSwapchainRepr(16, PL_COLOR_LEVELS_FULL);
				floatRepr.bits.color_depth = 8;
				floatRepr.bits.bit_shift = 8;
				Vpv::RenderParameters::ApplyResolvedOutputDepth(requested, floatRepr);
				Assert::AreEqual(16, floatRepr.bits.sample_depth);
				Assert::AreEqual(16, floatRepr.bits.color_depth,
					L"ApplyResolvedOutputDepth must restore/keep color_depth == 16 on float surface");
				Assert::AreEqual(0, floatRepr.bits.bit_shift,
					L"ApplyResolvedOutputDepth must keep bit_shift == 0 on float surface");
				Assert::IsFalse(SigmaDeltaDomain::FromTarget(floatRepr).supported,
					L"16-bit float surface must stay excluded from integer sigma-delta quantizer");
			}

			// In-test negative control (Rule 3): exact same Auto + 8-bit link + ApplyResolvedOutputDepth(8)
			// on an integer 10-bit surface (isFloatSurface == false, sample_depth == 10) DOES quantize
			// to color_depth == 8, bit_shift == 2 — proving the float bypass is active and specific.
			const LinkDepthResult link8 = MakeOkLink(NvBpcCode::Bpc8);
			const OutputDepthDecision intDec = Resolve(OutputDepthMode::Auto, link8, 10, false);
			Assert::AreEqual(8, intDec.effectiveColorDepth,
				L"Negative control: integer 10-bit surface must quantize to 8-bit on 8-bit link");
			Assert::IsFalse(intDec.quantizationBypassedForFloat);
			pl_color_repr intRepr = MakeSwapchainRepr(10, PL_COLOR_LEVELS_LIMITED);
			Vpv::RenderParameters::ApplyResolvedOutputDepth(intDec.effectiveColorDepth, intRepr);
			Assert::AreEqual(8, intRepr.bits.color_depth,
				L"Negative control: ApplyResolvedOutputDepth must mutate integer 10-bit repr to color_depth == 8");
			Assert::AreEqual(2, intRepr.bits.bit_shift);
			Assert::IsTrue(SigmaDeltaDomain::FromTarget(intRepr).supported);
		}

		// Blueprint 3.5 #6: Zero steady-state NVAPI polling. 1,000 queries on the same HMONITOR
		// hit the backend once; switching HMONITOR triggers query #2; Invalidate() triggers query #3.
		TEST_METHOD(MonitorChangeInvalidatesCacheSteadyStateZeroQueries)
		{
			const HMONITOR monA = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0xA001));
			const HMONITOR monB = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0xB002));

			FakeLinkDepthBackend fake;
			fake.perMonitor[monA] = MakeOkLink(NvBpcCode::Bpc8, "\\\\.\\DISPLAY_A");
			fake.perMonitor[monB] = MakeOkLink(NvBpcCode::Bpc10, "\\\\.\\DISPLAY_B");

			CachedLinkDepthQuery cache(&fake);
			Assert::IsFalse(cache.HasCachedResult());
			Assert::AreEqual(uint64_t{ 0 }, cache.BackendQueryCount());

			// 1,000 steady-state frames on monitor A -> exactly 1 backend query.
			for (int frame = 0; frame < 1000; ++frame)
			{
				const LinkDepthResult r = cache.Query(monA);
				Assert::AreEqual(static_cast<int>(LinkDepthQueryStatus::Ok), static_cast<int>(r.status));
				Assert::AreEqual(8, r.linkBpc);
				Assert::AreEqual(std::string("\\\\.\\DISPLAY_A"), r.displayName);
			}
			Assert::AreEqual(uint64_t{ 1 }, cache.BackendQueryCount(),
				L"1,000 steady-state frames on the same HMONITOR must execute exactly 1 backend query");
			Assert::AreEqual(uint64_t{ 1 }, fake.calls,
				L"Fake backend call counter must match BackendQueryCount() == 1");
			Assert::IsTrue(cache.HasCachedResult());
			Assert::IsTrue(cache.CachedMonitor() == monA);

			// Mutating the underlying link on monA WITHOUT Invalidate() must NOT re-poll the backend
			// (proves steady-state truly returns the cached value and does not secretly hit backend).
			fake.perMonitor[monA] = MakeOkLink(NvBpcCode::Bpc10, "\\\\.\\DISPLAY_A");
			const LinkDepthResult stillCached = cache.Query(monA);
			Assert::AreEqual(8, stillCached.linkBpc,
				L"Without monitor change or Invalidate(), cache must keep serving cached depth with 0 polling");
			Assert::AreEqual(uint64_t{ 1 }, cache.BackendQueryCount());

			// Switching to monitor B invalidates the per-monitor cache and executes query #2.
			for (int frame = 0; frame < 50; ++frame)
			{
				const LinkDepthResult r = cache.Query(monB);
				Assert::AreEqual(10, r.linkBpc);
				Assert::AreEqual(std::string("\\\\.\\DISPLAY_B"), r.displayName);
			}
			Assert::AreEqual(uint64_t{ 2 }, cache.BackendQueryCount(),
				L"Switching HMONITOR must trigger exactly 1 re-query (total == 2)");
			Assert::AreEqual(uint64_t{ 2 }, fake.calls);
			Assert::IsTrue(cache.CachedMonitor() == monB);

			// Simulate OnRefreshSwitchDone / display mode switch changing monB from 10-bit to 12-bit.
			fake.perMonitor[monB] = MakeOkLink(NvBpcCode::Bpc12, "\\\\.\\DISPLAY_B");
			const uint64_t epochBefore = cache.Epoch();
			cache.Invalidate();
			Assert::IsTrue(cache.Epoch() > epochBefore, L"Invalidate() must advance epoch");
			Assert::IsFalse(cache.HasCachedResult(), L"Invalidate() must mark cache stale immediately");
			Assert::IsNull(cache.CachedMonitor());

			for (int frame = 0; frame < 50; ++frame)
			{
				const LinkDepthResult r = cache.Query(monB);
				Assert::AreEqual(12, r.linkBpc, L"Post-Invalidate() query must observe refreshed 12-bit link");
			}
			Assert::AreEqual(uint64_t{ 3 }, cache.BackendQueryCount(),
				L"Invalidate() followed by 50 frames must trigger exactly 1 re-query (total == 3)");
			Assert::AreEqual(uint64_t{ 3 }, fake.calls);
			Assert::IsTrue(cache.HasCachedResult());
			Assert::IsTrue(cache.CachedMonitor() == monB);

			// In-test negative control (Rule 3): an uncached caller invoking the exact same
			// ILinkDepthBackend on the exact same 1,000-frame sequence on monA hits the backend 1,000 times.
			FakeLinkDepthBackend uncachedFake;
			uncachedFake.perMonitor[monA] = MakeOkLink(NvBpcCode::Bpc8, "\\\\.\\DISPLAY_A");
			for (int frame = 0; frame < 1000; ++frame)
			{
				const LinkDepthResult r = uncachedFake.QueryLinkDepth(monA);
				Assert::AreEqual(8, r.linkBpc);
			}
			Assert::AreEqual(uint64_t{ 1000 }, uncachedFake.calls,
				L"Negative control: uncached per-frame queries hit the backend 1,000 times vs 1 cached");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Audit04TrimmedParseModeCappedLinkComparisonAndAbove10BitIntegerNotice)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Audit04TrimmedParseModeCappedLinkComparisonAndAbove10BitIntegerNotice)
		{
			// 1. ParseMode trims surrounding ASCII whitespace while still rejecting unrecognized tokens.
			bool recognized = false;
			Assert::IsTrue(ParseMode("  10 \t\r\n", &recognized) == OutputDepthMode::Bits10 && recognized);
			Assert::IsTrue(ParseMode(" \tAUTO ", &recognized) == OutputDepthMode::Auto && recognized);
			Assert::IsTrue(ParseMode(" 12 ", &recognized) == OutputDepthMode::Bits12 && recognized);
			Assert::IsTrue(ParseMode("   ", &recognized) == OutputDepthMode::Auto && recognized);
			Assert::IsTrue(ParseMode(" 10x ", &recognized) == OutputDepthMode::Auto && !recognized,
				L"Negative control: trailing garbage after trimming must remain unrecognized");

			const LinkDepthResult link8 = MakeOkLink(NvBpcCode::Bpc8);
			const LinkDepthResult link10 = MakeOkLink(NvBpcCode::Bpc10);
			const LinkDepthResult link12 = MakeOkLink(NvBpcCode::Bpc12);

			// 2. Manual 12-bit capped to 10-bit swapchain on a 10-bit HDMI link has effectiveColorDepth == linkBpc (10):
			//    must NOT falsely warn "driver may truncate/dither", while still surfacing swapchain cap notice.
			const OutputDepthDecision cappedMatchesLink = Resolve(OutputDepthMode::Bits12, link10, 10, false);
			Assert::AreEqual(10, cappedMatchesLink.effectiveColorDepth);
			Assert::IsTrue(cappedMatchesLink.cappedToSwapchain && cappedMatchesLink.hasMismatchNotice);
			Assert::IsTrue(cappedMatchesLink.mismatchNotice.find("truncate/dither") == std::string::npos,
				L"DITH-P2-02: effective 10-bit matching 10-bit link must not warn driver may truncate/dither");
			Assert::IsTrue(cappedMatchesLink.mismatchNotice.find("matches 10-bit HDMI link") != std::string::npos);

			// 3. Manual 12-bit capped to 8-bit swapchain on a 10-bit HDMI link has effectiveColorDepth (8) < linkBpc (10):
			//    must describe below-link swapchain cap rather than truncation.
			const OutputDepthDecision cappedBelowLink = Resolve(OutputDepthMode::Bits12, link10, 8, false);
			Assert::AreEqual(8, cappedBelowLink.effectiveColorDepth);
			Assert::IsTrue(cappedBelowLink.cappedToSwapchain && cappedBelowLink.hasMismatchNotice);
			Assert::IsTrue(cappedBelowLink.mismatchNotice.find("truncate/dither") == std::string::npos);
			Assert::IsTrue(cappedBelowLink.mismatchNotice.find("below HDMI link depth") != std::string::npos);

			// Positive control: Manual 12-bit capped to 10-bit swapchain on an 8-bit HDMI link has effective (10) > link (8),
			// so truncation/dithering warning IS accurate and present.
			const OutputDepthDecision cappedAboveLink = Resolve(OutputDepthMode::Bits12, link8, 10, false);
			Assert::AreEqual(10, cappedAboveLink.effectiveColorDepth);
			Assert::IsTrue(cappedAboveLink.hasMismatchNotice);
			Assert::IsTrue(cappedAboveLink.mismatchNotice.find("driver may truncate/dither") != std::string::npos);

			// 4. Integer container > 10-bit (12-bit integer surface) exceeds SigmaDeltaDomain's 8/10-bit support and must emit a notice.
			const OutputDepthDecision auto12Int = Resolve(OutputDepthMode::Auto, link12, 12, false);
			Assert::AreEqual(12, auto12Int.effectiveColorDepth);
			Assert::IsTrue(auto12Int.hasMismatchNotice,
				L"DITH-P2-02: 12-bit integer output exceeds sigma-delta 8/10-bit domain and must raise hasMismatchNotice");
			Assert::IsTrue(auto12Int.mismatchNotice.find("8/10-bit") != std::string::npos);
		}
	};
}
