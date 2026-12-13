// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/modules/output/dither/HdmiLinkDepthQuery.h>

#include <algorithm>
#include <cctype>
#include <string>

namespace OutputDepthPolicy
{
	// Bit-depth domain bounds derived from existing VP-V contracts:
	// - kMinSigmaDeltaBits (8), kSigmaDeltaUpperBits (10): integer code domain supported by SigmaDeltaDomain.h.
	// - kMinFloatSurfaceBits (16): floating-point display surface threshold (VpvRenderParameters.h).
	constexpr int kMinSigmaDeltaBits = 8;
	constexpr int kSigmaDeltaUpperBits = 10;
	constexpr int kMinFloatSurfaceBits = 16;

	enum class OutputDepthMode : int
	{
		Auto = 0,
		Bits8 = 8,
		Bits10 = 10,
		Bits12 = 12,
	};

	inline const char* ToString(OutputDepthMode mode) noexcept
	{
		switch (mode)
		{
		case OutputDepthMode::Auto: return "auto";
		case OutputDepthMode::Bits8: return "8";
		case OutputDepthMode::Bits10: return "10";
		case OutputDepthMode::Bits12: return "12";
		default: return "auto";
		}
	}

	inline int ManualDepthBits(OutputDepthMode mode) noexcept
	{
		switch (mode)
		{
		case OutputDepthMode::Bits8: return 8;
		case OutputDepthMode::Bits10: return 10;
		case OutputDepthMode::Bits12: return 12;
		case OutputDepthMode::Auto:
		default:
			return 0;
		}
	}

	inline OutputDepthMode ParseMode(const std::string& value, bool* recognized = nullptr)
	{
		auto isAsciiWs = [](char c)
		{
			return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
		};
		size_t start = 0;
		size_t end = value.size();
		while (start < end && isAsciiWs(value[start])) ++start;
		while (end > start && isAsciiWs(value[end - 1])) --end;

		std::string lower;
		lower.reserve(end - start);
		for (size_t i = start; i < end; ++i)
			lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(value[i]))));

		if (lower.empty() || lower == "auto")
		{
			if (recognized) *recognized = true;
			return OutputDepthMode::Auto;
		}
		if (lower == "8")
		{
			if (recognized) *recognized = true;
			return OutputDepthMode::Bits8;
		}
		if (lower == "10")
		{
			if (recognized) *recognized = true;
			return OutputDepthMode::Bits10;
		}
		if (lower == "12")
		{
			if (recognized) *recognized = true;
			return OutputDepthMode::Bits12;
		}
		if (recognized) *recognized = false;
		return OutputDepthMode::Auto;
	}

	struct OutputDepthDecision
	{
		int effectiveColorDepth = 0;               // Target color_depth for pl_color_repr & SigmaDeltaDomain
		int linkBitDepth = 0;                      // Queried real HDMI link BPC (0 when unavailable / default)
		bool autoMatched = false;                  // True when Auto matched a valid queried link depth
		bool cappedToSwapchain = false;            // True when requested/queried depth exceeded swapchain container
		bool quantizationBypassedForFloat = false; // True when float / >= 16-bit surface stays unquantized
		bool hasMismatchNotice = false;
		bool hasQueryNotice = false;
		std::string mismatchNotice;                // Visible notice when manual depth disagrees with link or is capped
		std::string queryNotice;                   // Visible notice when NVAPI query unavailable / unknown / refused
		std::string statusLine;                    // Concise Ctrl+I / Config status summary
	};

	namespace detail
	{
		inline std::string QueryReasonText(const LinkDepthResult& link)
		{
			if (!link.errorDetail.empty())
				return link.errorDetail;
			return std::string(ToString(link.status));
		}

		inline void AppendSigmaDeltaDomainNotice(OutputDepthDecision& decision)
		{
			if (decision.effectiveColorDepth <= kSigmaDeltaUpperBits)
				return;
			const std::string sdNote = std::to_string(decision.effectiveColorDepth)
				+ "-bit integer output exceeds sigma-delta 8/10-bit domain";
			decision.hasMismatchNotice = true;
			if (decision.mismatchNotice.empty())
				decision.mismatchNotice = sdNote;
			else
				decision.mismatchNotice += "; " + sdNote;
			decision.statusLine += " (" + sdNote + ")";
		}
	}

	// Pure resolver: maps (setting, queried HDMI link result, swapchain sample depth, float flag)
	// to the effective quantization depth and visible diagnostic / fallback notices.
	//
	// Invariants enforced:
	//  1. Float surfaces (isFloatSurface || swapchainSampleDepth >= 16) are NEVER quantized to 8/10/12-bit.
	//  2. Integer surfaces always satisfy effectiveColorDepth <= containerDepth (SigmaDeltaDomain contract).
	//  3. Auto matches min(queriedLinkBpc, containerDepth); NV_BPC_6 (< 8-bit) is visibly refused for
	//     sigma-delta and clamped to containerDepth; unavailable/unknown falls back visibly to containerDepth.
	//  4. Manual (8/10/12) applies min(manualDepth, containerDepth), compares effectiveColorDepth against
	//     linkBpc for truncation vs below-link diagnostics, and emits a visible notice whenever capped or
	//     whenever effectiveColorDepth > 10 on an integer container.
	inline OutputDepthDecision Resolve(
		OutputDepthMode setting,
		const LinkDepthResult& link,
		int swapchainSampleDepth,
		bool isFloatSurface)
	{
		OutputDepthDecision decision;
		const bool hasValidLink = link.HasValidLinkDepth();
		decision.linkBitDepth = hasValidLink ? link.linkBpc : 0;

		// 1. Float / >= 16-bit surfaces stay unquantized regardless of output_depth setting.
		if (isFloatSurface || swapchainSampleDepth >= kMinFloatSurfaceBits)
		{
			decision.effectiveColorDepth = (swapchainSampleDepth >= kMinFloatSurfaceBits)
				? swapchainSampleDepth
				: kMinFloatSurfaceBits;
			decision.quantizationBypassedForFloat = true;
			decision.statusLine = "output depth: " + std::to_string(decision.effectiveColorDepth)
				+ "-bit float surface (unquantized)";
			if (hasValidLink)
			{
				decision.statusLine += "; HDMI link " + std::to_string(link.linkBpc) + "-bit";
			}
			return decision;
		}

		// Integer swapchain container depth (matches SigmaDeltaDomain::FromTarget default when unset).
		const int containerDepth = swapchainSampleDepth > 0 ? swapchainSampleDepth : kMinSigmaDeltaBits;

		// 2. Auto mode: match real HDMI link BPC, capped to the swapchain container.
		if (setting == OutputDepthMode::Auto)
		{
			if (!hasValidLink)
			{
				decision.effectiveColorDepth = containerDepth;
				decision.hasQueryNotice = true;
				decision.queryNotice = "HDMI link depth unavailable (" + detail::QueryReasonText(link)
					+ "); following " + std::to_string(containerDepth) + "-bit swapchain";
				decision.statusLine = decision.queryNotice;
				detail::AppendSigmaDeltaDomainNotice(decision);
				return decision;
			}

			// NV_BPC_6 (below 8-bit) is unsupported by SigmaDeltaDomain; refuse visibly and follow swapchain.
			if (link.linkBpc < kMinSigmaDeltaBits)
			{
				decision.effectiveColorDepth = containerDepth;
				decision.hasQueryNotice = true;
				decision.queryNotice = "HDMI link reports " + std::to_string(link.linkBpc)
					+ "-bit (unsupported by sigma-delta); following "
					+ std::to_string(containerDepth) + "-bit swapchain";
				decision.statusLine = decision.queryNotice;
				detail::AppendSigmaDeltaDomainNotice(decision);
				return decision;
			}

			decision.autoMatched = true;
			if (link.linkBpc > containerDepth)
			{
				decision.effectiveColorDepth = containerDepth;
				decision.cappedToSwapchain = true;
				decision.statusLine = "HDMI link " + std::to_string(link.linkBpc)
					+ "-bit; capped to " + std::to_string(containerDepth) + "-bit swapchain";
			}
			else
			{
				decision.effectiveColorDepth = link.linkBpc;
				decision.statusLine = "auto-matched " + std::to_string(link.linkBpc)
					+ "-bit HDMI link (" + std::to_string(containerDepth) + "-bit swapchain)";
			}
			detail::AppendSigmaDeltaDomainNotice(decision);
			return decision;
		}

		// 3. Manual mode (8 / 10 / 12): force min(manualDepth, containerDepth) with visible mismatch/cap checks.
		const int manualDepth = ManualDepthBits(setting);
		decision.effectiveColorDepth = (std::min)(manualDepth, containerDepth);
		decision.cappedToSwapchain = (manualDepth > containerDepth);

		if (hasValidLink && decision.effectiveColorDepth != link.linkBpc)
		{
			decision.hasMismatchNotice = true;
			const char* consequence = (decision.effectiveColorDepth > link.linkBpc)
				? "driver may truncate/dither"
				: (decision.cappedToSwapchain
					? "capped swapchain depth below HDMI link depth"
					: "manual override below HDMI link depth");
			if (decision.cappedToSwapchain)
			{
				decision.mismatchNotice = "output depth set to " + std::to_string(manualDepth)
					+ "-bit (capped to " + std::to_string(containerDepth)
					+ "-bit swapchain), but HDMI link reports " + std::to_string(link.linkBpc)
					+ "-bit (" + consequence + ")";
			}
			else
			{
				decision.mismatchNotice = "output depth set to " + std::to_string(manualDepth)
					+ "-bit, but HDMI link reports " + std::to_string(link.linkBpc)
					+ "-bit (" + consequence + ")";
			}
			decision.statusLine = decision.mismatchNotice;
			detail::AppendSigmaDeltaDomainNotice(decision);
			return decision;
		}

		if (decision.cappedToSwapchain)
		{
			decision.hasMismatchNotice = true;
			decision.mismatchNotice = "output depth set to " + std::to_string(manualDepth)
				+ "-bit; capped to " + std::to_string(containerDepth) + "-bit swapchain";
			if (hasValidLink)
			{
				decision.mismatchNotice += " (matches " + std::to_string(link.linkBpc) + "-bit HDMI link)";
			}
		}

		if (!hasValidLink)
		{
			decision.hasQueryNotice = true;
			decision.queryNotice = "HDMI link depth unavailable (" + detail::QueryReasonText(link)
				+ "); manual " + std::to_string(manualDepth) + "-bit unverified";
		}

		if (decision.hasMismatchNotice && decision.hasQueryNotice)
		{
			decision.statusLine = decision.mismatchNotice + "; " + decision.queryNotice;
		}
		else if (decision.hasMismatchNotice)
		{
			decision.statusLine = decision.mismatchNotice;
		}
		else if (hasValidLink)
		{
			decision.statusLine = "manual " + std::to_string(manualDepth) + "-bit (matches "
				+ std::to_string(link.linkBpc) + "-bit HDMI link; "
				+ std::to_string(containerDepth) + "-bit swapchain)";
		}
		else
		{
			decision.statusLine = "manual " + std::to_string(manualDepth)
				+ "-bit (HDMI link unverified; " + std::to_string(containerDepth) + "-bit swapchain)";
		}
		detail::AppendSigmaDeltaDomainNotice(decision);
		return decision;
	}
}
