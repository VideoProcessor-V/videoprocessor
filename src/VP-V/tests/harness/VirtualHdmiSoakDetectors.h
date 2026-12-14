// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// soak-shader: the soak detectors shared by BOTH soak harnesses (VirtualHdmiSoakCommon.h for the exhaustive
// suite and VirtualHdmiSoakTests.cpp), so no weaker copy survives in either: the render-thread shader-compile
// counter windows (VpvCalls::GetShaderCompileStats) and the libplacebo error scan. Header-only, no test framework.
// SW-HARNESS item 4 (audit S07 S11): the leg log parser too (ScanLegLog): both suites parse a leg's log through it,
// so the old suite gets the exhaustive suite's fail-closed tokens (compute-once DUPLICATE, gpu UNATTRIBUTED lines,
// ignored/rejected configuration) instead of its own weaker copy.

#include <IRenderer.h>
#include <VP-V/abi/VpvHostCalls.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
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
		return ReadShaderCompileStats(&VpvCalls::GetShaderCompileStats<long long, long long, long long>, extension);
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

	// -------------------------------------------------------------------------
	// SW-HARNESS item 4: the one leg log parser of both soak suites
	// -------------------------------------------------------------------------
	struct ExactLogTokenCounts
	{
		int slotReleaseExactOrderErrors = 0;   // "slot-release exact-order errors"
		int orderError = 0;                    // "order_error"
		int fillDeclined = 0;                  // "fill_declined"
		int computeOnceDuplicate = 0;          // "Compute-once DUPLICATE"
		int computeOnceGpuUnattributed = 0;    // "Compute-once gpu UNATTRIBUTED"
		int ditherNeedFallbackTransitions = 0; // "Fallbacks engaged: ... dither need ..." / "Fallbacks cleared" transitions
		int compatibleLiveUpdates = 0;         // "compatible live update queued" (HIGH-1)
		int configIgnoredOrWarned = 0;         // DELTA-BLOCKER-1 hard schema/warning watchdog
	};

	inline std::string ParseAdapterNameFromLog(const std::vector<std::string>& log)
	{
		const std::string dxgiKey = "libplacebo DXGI adapter: name=";
		const std::string initKey = "libplacebo initialized: D3D11 on ";
		for (const std::string& line : log)
		{
			const size_t at = line.find(dxgiKey);
			if (at != std::string::npos)
			{
				const size_t from = at + dxgiKey.size();
				const size_t end = line.find(" luid=", from);
				return line.substr(from, end == std::string::npos ? std::string::npos : end - from);
			}
		}
		for (const std::string& line : log)
		{
			const size_t at = line.find(initKey);
			if (at != std::string::npos)
			{
				const size_t from = at + initKey.size();
				const size_t comma = line.find(',', from);
				return line.substr(from, comma == std::string::npos ? std::string::npos : comma - from);
			}
		}
		return std::string();
	}

	// Everything one leg's log says. Defaults are the fail-closed "not seen" values (-1 = no summary / no line).
	struct LegLogScan
	{
		std::string adapterName;
		int shaderCacheLoadedObjects = -1;
		int shaderCacheSavedObjects = -1;
		int diagReadbackObjects = -1;
		long long gpuPasses = -1;
		long long gpuUnattributed = -1;
		std::string computeOnceDuplicateDetail;
		std::string gpuUnattributedDetail;
		std::string configWarningDetail;
		ExactLogTokenCounts exactTokens;
		std::vector<std::string> captureJsons;
		std::vector<size_t> captureLineIndex;   // the log line of each capture (the exhaustive runner times them)
		int postWarmupLogCompiles = 0;
		int logErrorsOrNans = 0;
		std::string errorDetail;
		int allowedKnownPreOutputErrors = 0;
	};

	inline LegLogScan ScanLegLog(const std::vector<std::string>& log, size_t warmupLogMark)
	{
		LegLogScan out;
		out.adapterName = ParseAdapterNameFromLog(log);
		LibplaceboErrorScan libplaceboErrors;
		bool ditherNeedPrevEngaged = false;
		for (size_t i = 0; i < log.size(); ++i)
		{
			const std::string& line = log[i];
			size_t at = line.find("libplacebo persistent shader cache loaded: ");
			if (at != std::string::npos)
				out.shaderCacheLoadedObjects = std::atoi(line.c_str() + at + 43);

			at = line.find("libplacebo persistent shader cache saved: ");
			if (at != std::string::npos)
				out.shaderCacheSavedObjects = std::atoi(line.c_str() + at + 42);

			at = line.find("libplacebo output diagnostic readback:");
			if (at != std::string::npos)
			{
				const size_t objAt = line.find(" objects=", at);
				if (objAt != std::string::npos)
					out.diagReadbackObjects = std::atoi(line.c_str() + objAt + 9);
			}

			// SHOULD-4 exact token scanners
			if (line.find("slot-release exact-order errors") != std::string::npos)
				++out.exactTokens.slotReleaseExactOrderErrors;
			if (line.find("order_error") != std::string::npos)
				++out.exactTokens.orderError;
			if (line.find("fill_declined") != std::string::npos)
				++out.exactTokens.fillDeclined;
			at = line.find("Compute-once DUPLICATE");
			if (at != std::string::npos)
			{
				++out.exactTokens.computeOnceDuplicate;
				out.computeOnceDuplicateDetail += line.substr(at) + "\n";
			}
			at = line.find("Compute-once gpu UNATTRIBUTED");
			if (at != std::string::npos)
			{
				++out.exactTokens.computeOnceGpuUnattributed;
				out.gpuUnattributedDetail += line.substr(at) + "; ";
			}
			if (line.find("Fallbacks cleared") != std::string::npos)
			{
				if (ditherNeedPrevEngaged)
				{
					if (i >= warmupLogMark)
						++out.exactTokens.ditherNeedFallbackTransitions;
					ditherNeedPrevEngaged = false;
				}
			}
			else
			{
				const size_t fbAt = line.find("Fallbacks engaged:");
				if (fbAt != std::string::npos)
				{
					const std::string tail = line.substr(fbAt + 18);
					const bool engagedNow =
						tail.find("dither need") != std::string::npos ||
						tail.find("dither_need") != std::string::npos;
					if (engagedNow != ditherNeedPrevEngaged)
					{
						if (i >= warmupLogMark)
							++out.exactTokens.ditherNeedFallbackTransitions;
						ditherNeedPrevEngaged = engagedNow;
					}
				}
			}
			if (line.find("compatible live update queued") != std::string::npos)
				++out.exactTokens.compatibleLiveUpdates;

			// DELTA-BLOCKER-1 hard watchdog: never allow silently ignored or rejected unified profiles!
			if (line.find("unified renderer configuration ignored") != std::string::npos ||
				line.find("unified renderer profile selection failed") != std::string::npos ||
				line.find("configuration warning") != std::string::npos ||
				line.find("configuration rejected") != std::string::npos ||
				line.find("Dynamic Drive: WARNING") != std::string::npos)
			{
				++out.exactTokens.configIgnoredOrWarned;
				if (out.configWarningDetail.empty())
					out.configWarningDetail = line;
			}

			at = line.find("Compute-once summary ");
			if (at != std::string::npos)
			{
				const size_t gp = line.find(" gpu-passes ", at);
				const size_t gu = line.find(" gpu-unattributed ", at);
				if (gp != std::string::npos)
					out.gpuPasses = std::atoll(line.c_str() + gp + 12);
				if (gu != std::string::npos)
					out.gpuUnattributed = std::atoll(line.c_str() + gu + 18);
			}

			at = line.find("Rendered-output capture complete");
			if (at != std::string::npos)
			{
				const size_t m = line.find("metadata=", at);
				if (m != std::string::npos)
				{
					const size_t end = line.find(" raw_bytes=", m);
					out.captureJsons.push_back(line.substr(m + 9, end == std::string::npos ? std::string::npos : end - m - 9));
					out.captureLineIndex.push_back(i);
				}
			}

			// Post-warmup shader recompilations or pipeline rebuilds named in the log.
			if (i >= warmupLogMark)
			{
				const bool isCompile =
					(line.find("Spent ") != std::string::npos &&
					 (line.find("compiling") != std::string::npos ||
					  line.find("translating") != std::string::npos ||
					  line.find("creating pipeline") != std::string::npos ||
					  line.find("shader") != std::string::npos)) ||
					line.find("Re-base shader warm-up") != std::string::npos ||
					line.find("Compiling shader") != std::string::npos;
				if (isCompile)
					++out.postWarmupLogCompiles;
			}

			// Fatal GPU/device/NaN errors in the log.
			if (line.find("DXGI_ERROR_DEVICE_REMOVED") != std::string::npos ||
				line.find("DXGI_ERROR_DEVICE_RESET") != std::string::npos ||
				line.find("E_OUTOFMEMORY") != std::string::npos ||
				line.find("pl_pass_run failed") != std::string::npos ||
				line.find("NaN") != std::string::npos ||
				line.find("-nan") != std::string::npos)
			{
				++out.logErrorsOrNans;
				if (out.errorDetail.empty())
					out.errorDetail = line;
			}

			if (libplaceboErrors.Fails(line))
			{
				++out.logErrorsOrNans;
				if (out.errorDetail.empty())
					out.errorDetail = line;
			}
		}
		out.allowedKnownPreOutputErrors = libplaceboErrors.allowedKnownBug;
		return out;
	}

	// TD-14: Pure helper so occluded/headless runs only count as presented when the GPU
	// actually processed frames (finalGpuSourceSeq > 0 && framesSubmitted > 0).
	inline bool ComputeLegPresented(bool hasPresentedLiveFrame, bool allowOccluded,
		uint64_t finalGpuSourceSeq, int framesSubmitted) noexcept
	{
		return hasPresentedLiveFrame || (allowOccluded && finalGpuSourceSeq > 0 && framesSubmitted > 0);
	}

	// The leg-health verdict on a scan that BOTH suites apply (fail closed): compute-once duplicates, gpu-unattributed
	// lines and ignored/rejected configuration each fail a leg. Returns the reasons; empty = healthy on these tokens.
	inline std::string LegLogTokenFailures(const LegLogScan& scan)
	{
		std::string why;
		if (scan.exactTokens.computeOnceDuplicate != 0)
			why += "Compute-once DUPLICATE x" + std::to_string(scan.exactTokens.computeOnceDuplicate) + ": " +
				scan.computeOnceDuplicateDetail + "; ";
		if (scan.exactTokens.computeOnceGpuUnattributed != 0)
			why += "Compute-once gpu UNATTRIBUTED x" + std::to_string(scan.exactTokens.computeOnceGpuUnattributed) + ": " +
				scan.gpuUnattributedDetail + "; ";
		if (scan.exactTokens.configIgnoredOrWarned != 0)
			why += "configuration ignored/warned/rejected x" + std::to_string(scan.exactTokens.configIgnoredOrWarned) + ": " +
				scan.configWarningDetail + "; ";
		return why;
	}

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
			if (taken >= maxLines ||
				(line.find("Shader compile while playing:") == std::string::npos &&
				 line.find("Shader compile between frames:") == std::string::npos))
				continue;
			text += "\n  " + line;
			++taken;
		}
		return text;
	}
}
