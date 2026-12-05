// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// soak-shader: the soak detectors shared by BOTH soak harnesses (VirtualHdmiSoakCommon.h for the exhaustive
// suite and VirtualHdmiSoakTests.cpp), so no weaker copy survives in either: the render-thread shader-compile
// counter windows (VpvCalls::GetShaderCompileStats) and the libplacebo error scan. Header-only, no test framework.

#include <IRenderer.h>
#include <VP-V/abi/VpvHostCalls.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace SoakCommon
{
	// -------------------------------------------------------------------------
	// soak-shader: render-thread shader-compile counter windows (spec 4b harness side)
	// -------------------------------------------------------------------------
	struct ShaderCompileSample
	{
		bool valid = false;
		long long render = 0;
		long long ambiguous = 0;
		long long objects = 0;
	};

	// Deduces the counter types from the VpvCalls signature, so the harness reads whatever integer
	// widths the export uses. Returns an invalid sample when the renderer cannot answer.
	template <class R, class A, class O>
	inline ShaderCompileSample ReadShaderCompileStats(bool (*get)(IVideoRenderer*, R&, A&, O&), IVideoRenderer* extension)
	{
		ShaderCompileSample sample;
		R render{};
		A ambiguous{};
		O objects{};
		if (!extension || !get(extension, render, ambiguous, objects))
			return sample;
		sample.valid = true;
		sample.render = static_cast<long long>(render);
		sample.ambiguous = static_cast<long long>(ambiguous);
		sample.objects = static_cast<long long>(objects);
		return sample;
	}

	inline ShaderCompileSample SampleShaderCompiles(IVideoRenderer* extension)
	{
		return ReadShaderCompileStats(&VpvCalls::GetShaderCompileStats, extension);
	}

	// The renderer itself (not the harness's send count) has reached `targetSeq`: presented, or GPU-completed
	// under VP_TEST_ALLOW_OCCLUDED_DESKTOP; both advance latestGpuSourceSequence.
	inline bool RendererReachedSourceSeq(IVideoRenderer* renderer, uint64_t targetSeq)
	{
		RendererRenderLoad load{};
		return renderer && renderer->GetRenderLoad(load) && load.latestGpuSourceSequence >= targetSeq;
	}

	// Accumulates counter deltas over the measured windows of one leg: from the renderer-side warm-up mark
	// to the leg's end, split at mid-leg renderer rebuilds (each renderer instance has its own counter).
	// Anything that makes a delta unmeasurable marks the window broken: the leg then fails closed.
	struct ShaderCompileWindow
	{
		bool open = false;
		bool everOpened = false;
		bool broken = false;
		bool wentBackwards = false;   // readable but inconsistent: never acceptable, whatever the leg expects
		ShaderCompileSample base;
		long long render = 0;
		long long ambiguous = 0;
		std::string detail;

		void Fail(const std::string& why)
		{
			broken = true;
			if (!detail.empty())
				detail += "; ";
			detail += why;
		}

		void Open(const ShaderCompileSample& sample, const std::string& where)
		{
			everOpened = true;
			if (!sample.valid)
			{
				Fail("compile counter unavailable at " + where);
				return;
			}
			base = sample;
			open = true;
		}

		void Close(const ShaderCompileSample& sample, const std::string& where)
		{
			if (!open)
				return;
			open = false;
			if (!sample.valid)
			{
				Fail("compile counter unavailable at " + where);
				return;
			}
			if (sample.render < base.render || sample.ambiguous < base.ambiguous)
			{
				wentBackwards = true;
				Fail("compile counter went backwards at " + where);
				return;
			}
			const long long renderDelta = sample.render - base.render;
			const long long ambiguousDelta = sample.ambiguous - base.ambiguous;
			render += renderDelta;
			ambiguous += ambiguousDelta;
			if (renderDelta > 0 || ambiguousDelta > 0)
			{
				if (!detail.empty())
					detail += "; ";
				detail += "+" + std::to_string(renderDelta) + " render / +" + std::to_string(ambiguousDelta) +
					" ambiguous compiles up to " + where + " (cache objects " + std::to_string(sample.objects) + ")";
			}
		}
	};

	// What one leg's counter window adds to postWarmupShaderCompiles.
	//  - expectCounter (VP-V legs): an unmeasurable window fails closed (1); otherwise render compiles, plus
	//    ambiguous ones unless the leg expects worker warm-ups.
	//  - !expectCounter (Original-pathway legs): an unreadable counter is the expected "inactive" state (0); a
	//    readable one must show no growth (any growth is charged); a counter that went backwards always fails.
	inline long long ChargeShaderCompileWindow(const ShaderCompileWindow& window, bool expectCounter, bool expectWorkerWarmups,
		std::string& why)
	{
		why.clear();
		if (expectCounter)
		{
			if (window.broken)
			{
				why = "shader-compile counter unmeasurable on a leg that expects it (fail closed)";
				return 1;
			}
			return window.render + (expectWorkerWarmups ? 0 : window.ambiguous);
		}
		if (window.wentBackwards)
		{
			why = "shader-compile counter went backwards on a leg that expects it inactive";
			return 1;
		}
		if (window.broken)
			return 0;
		const long long growth = window.render + window.ambiguous;
		if (growth > 0)
			why = "shader-compile counter active (growth) on a leg that expects it inactive";
		return growth;
	}

	// soak-shader B1 (spec 5c, "B1 outcome"): every libplacebo error or fatal line fails a leg. The ONE
	// documented allow-list entry: libplacebo 7.360.1's own symptom of its PRE_OUTPUT texture-hook bug,
	// exactly "Attempted to modify an immutable shader!", and only AFTER this leg's log has shown that VP's
	// OutputEncodingRepair is active (the repair compensates for that bug; docs/audit/fix-output-encoding.md,
	// "Verified OK (a)"). The same message without an active repair, or any other libplacebo error, fails.
	struct LibplaceboErrorScan
	{
		static constexpr const char* kRepairActive = "output encoding repair active";
		static constexpr const char* kKnownPreOutputBug = "Attempted to modify an immutable shader!";
		// Logged once by every renderer creation (VpvRenderer.cpp, "VP build identity: module=renderer ..."). A new
		// renderer has not activated the repair yet: the allowance ends there (train-2 review S1).
		static constexpr const char* kRendererCreated = "VP build identity: module=renderer";
		// The host's fallback line when libplacebo disabled the repair hook: the picture is unencoded, the leg fails
		// and the allowance ends.
		static constexpr const char* kRepairDisabled = "output encoding repair was disabled";
		// Per rendered frame, the 7.360.1 symptom is logged once or twice (the audit's measure); more is not the
		// known bug. Slack for render attempts not yet resolved when the leg reads the count: twice the queue depth.
		static constexpr long long kKnownBugPerFrame = 2;
		static constexpr long long kRenderAttemptSlack = 16;

		bool repairActive = false;
		int allowedKnownBug = 0;

		// The text after "libplacebo [error]: ", without trailing CR / spaces; empty when not an error line.
		static bool ErrorText(const std::string& line, std::string& text)
		{
			static const std::string tag = "libplacebo [error]";
			const size_t at = line.find(tag);
			if (at == std::string::npos)
				return false;
			size_t start = at + tag.size();
			if (start < line.size() && line[start] == ':')
				++start;
			while (start < line.size() && line[start] == ' ')
				++start;
			text = line.substr(start);
			while (!text.empty() && (text.back() == '\r' || text.back() == ' '))
				text.pop_back();
			return true;
		}

		// True when `line` fails the leg. Lines are fed in log order.
		bool Fails(const std::string& line)
		{
			if (line.find(kRendererCreated) != std::string::npos)
				repairActive = false;
			if (line.find(kRepairDisabled) != std::string::npos)
			{
				repairActive = false;
				return true;
			}
			if (line.find(kRepairActive) != std::string::npos)
				repairActive = true;
			if (line.find("libplacebo [fatal]") != std::string::npos)
				return true;
			std::string text;
			if (!ErrorText(line, text))
				return false;
			if (repairActive && text == kKnownPreOutputBug)
			{
				++allowedKnownBug;
				return false;
			}
			return true;
		}

		// More accepted known-bug lines than the renderers can have produced: not the known bug. `renderAttempts`
		// is the leg's render attempts summed over its renderer instances; negative = unknown (no bound applied).
		bool BudgetExceeded(long long renderAttempts) const
		{
			if (renderAttempts < 0)
				return false;
			return allowedKnownBug > kKnownBugPerFrame * (renderAttempts + kRenderAttemptSlack);
		}
	};

	// The renderer's render attempts so far (latestGpuSubmissionSerial); -1 when it cannot say.
	inline long long RenderAttempts(IVideoRenderer* renderer)
	{
		RendererRenderLoad load{};
		if (!renderer || !renderer->GetRenderLoad(load))
			return -1;
		return static_cast<long long>(load.latestGpuSubmissionSerial);
	}

	// -------------------------------------------------------------------------
	// L2 (l2-warm-spec.md, GPU acceptance): no render-thread shader compile on any frame after the renderer's first
	// frame window, the post-reset frames included. The renderer's counter does the per-frame split itself
	// (Stats::renderCompilesAfterFirstFrame / ambiguousCompilesAfterFirstFrame), so the harness never races the render
	// thread to find "frame 1". The judged span ends at the leg's first contract change (a live settings apply, a
	// window or format switch, the VP-V -> Original flip) or at the leg's end: a changed contract may legitimately
	// rebuild Bill's own shaders, which no VP-V warm-up can cover.
	// -------------------------------------------------------------------------
	struct FirstFrameCompileSample
	{
		bool valid = false;      // the renderer answered the stats command
		bool exported = false;   // ... and the answer carries both after-first-frame keys (an older renderer does not)
		long long renderAfter = 0;
		long long ambiguousAfter = 0;
		long long render = 0;    // the totals (first frame included), for the message
		long long ambiguous = 0;
	};

	using ModuleCommandFn = bool (*)(IVideoRenderer*, const char*, const char*, CString&);

	// True when `text` has a line starting with `key` (key includes the '=').
	inline bool StatsTextHasKey(const std::string& text, const std::string& key)
	{
		return text.compare(0, key.size(), key) == 0 || text.find("\n" + key) != std::string::npos;
	}

	inline FirstFrameCompileSample ParseFirstFrameCompiles(const std::string& text)
	{
		FirstFrameCompileSample sample;
		VpShaderCompile::Stats stats;
		if (!VpShaderCompile::ParseStats(text, stats))
			return sample;
		sample.valid = true;
		sample.exported = StatsTextHasKey(text, "render_compiles_after_first_frame=") &&
			StatsTextHasKey(text, "ambiguous_compiles_after_first_frame=");
		sample.renderAfter = static_cast<long long>(stats.renderCompilesAfterFirstFrame);
		sample.ambiguousAfter = static_cast<long long>(stats.ambiguousCompilesAfterFirstFrame);
		sample.render = static_cast<long long>(stats.renderCompiles);
		sample.ambiguous = static_cast<long long>(stats.ambiguousCompiles);
		return sample;
	}

	inline FirstFrameCompileSample ReadFirstFrameCompiles(ModuleCommandFn invoke, IVideoRenderer* extension)
	{
		CString reply;
		if (!extension || !invoke(extension, "shader_compile", "stats", reply))
			return FirstFrameCompileSample{};
		return ParseFirstFrameCompiles(std::string(CStringA(reply).GetString()));
	}

	// The end of the judged span. The first call wins: the first contract change ends the span.
	struct FirstFrameCompileCut
	{
		bool taken = false;
		FirstFrameCompileSample sample;
		long long submissions = -1;   // the renderer's latest GPU submission serial at the cut (RenderAttempts)
		std::string where;

		void Record(const FirstFrameCompileSample& at, long long submitted, const std::string& what)
		{
			if (taken)
				return;
			taken = true;
			sample = at;
			submissions = submitted;
			where = what;
		}

		void Take(IVideoRenderer* renderer, IVideoRenderer* extension, const std::string& what)
		{
			if (taken)
				return;
			Record(ReadFirstFrameCompiles(&VpvCalls::InvokeModuleCommand, extension), RenderAttempts(renderer), what);
		}
	};

	// The verdict (pure). Fails closed when the span was never cut, the counter is unreadable or does not export the
	// split, or the span ended before the renderer's second submission (nothing after the first frame was judged).
	// Ambiguous growth is a failure too (spec 5d: legs keep expectWorkerWarmups=false).
	inline bool JudgeCompilesAfterFirstFrame(const FirstFrameCompileCut& cut, std::string& message)
	{
		if (!cut.taken)
		{
			message = "compiles after the first frame were never measured (fail closed)";
			return false;
		}
		if (!cut.sample.valid)
		{
			message = "shader-compile counter unreadable at " + cut.where + " (fail closed)";
			return false;
		}
		if (!cut.sample.exported)
		{
			message = "the renderer does not export compiles after the first frame (fail closed)";
			return false;
		}
		if (cut.submissions < 2)
		{
			message = "the judged span ended at " + cut.where + " before a second render submission (" +
				std::to_string(cut.submissions) + "): nothing after the first frame was judged (fail closed)";
			return false;
		}
		const std::string totals = " (leg totals " + std::to_string(cut.sample.render) + " render / " +
			std::to_string(cut.sample.ambiguous) + " ambiguous, first frame included; " + std::to_string(cut.submissions) + " submissions)";
		if (cut.sample.renderAfter > 0 || cut.sample.ambiguousAfter > 0)
		{
			message = "+" + std::to_string(cut.sample.renderAfter) + " render / +" + std::to_string(cut.sample.ambiguousAfter) +
				" ambiguous shader compiles after the first frame window, up to " + cut.where + totals;
			return false;
		}
		message = "no shader compile after the first frame window, up to " + cut.where + totals;
		return true;
	}

	// Diagnostics only (never a verdict): the renderer's own attribution lines, so a failure names the passes.
	inline std::string CompileOwnerLines(const std::vector<std::string>& log, size_t maxLines)
	{
		std::string text;
		size_t taken = 0;
		for (const std::string& line : log)
		{
			if (taken >= maxLines || line.find("Shader compile while playing:") == std::string::npos)
				continue;
			text += "\n  " + line;
			++taken;
		}
		return text;
	}
}
