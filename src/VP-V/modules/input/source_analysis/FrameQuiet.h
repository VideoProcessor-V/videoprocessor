// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/drive/led_measure/NativeReadback.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>

#include <cstdint>

// fx/dv-frame-quiet: no native D3D11 work inside libplacebo's frame, and the source-resolution
// monitor in frame-bound mode. The renderer host (Bill's file) keeps call sites only:
//   Arm()    once per render, before the frame's hooks run;
//   Begin()  once per NEW source frame, before the render (the monitor's CPU part, frame-bound on);
//   Seconds() the source time handed to the monitor's decision calls (AutoFactors, AutoTransition);
//   End()    after the frame's submit: the monitor's tile pass and copy, then the copies the hooks
//            (adaptive downscale statistics, LED measurement) recorded, then the status decision.
//
// Why: the odd renders of the DV capture test (DolbyVisionGpuUnpackMatchesTheCpuUnpackThroughTheRenderer,
// NVIDIA only) followed the monitor's tile compute pass and its native CopyResource issued before
// pl_render_image; issuing them after the frame's submit removed ~97% of the odd frames (record:
// D:\codex\videoprocessor\fxdv-disc-trx). The tile pass reads the NATIVE source plane, so it does not
// need to run before the render; the hooks' statistics are written by their passes inside the frame
// (those stay) but their native copy + fence signal are recorded and issued here (NativeReadback.h,
// DeferredCopies). The monitor's results then depend on the frame sequence, not on readback timing:
// frame-bound mode releases the analysis of frames <= s - D at frame s (SourceResolutionMonitor.h).
//
// Header-only, C++14. Render thread only.
namespace FrameQuiet
{
	// Frames the monitor's decisions lag the analysis by (frame-bound D). A tile copy is issued at the end
	// of frame s, collected at the end of frame s+1 or a few frames later (the fence), analysed on the
	// worker in milliseconds, and applied at frame s + D. Frames, not seconds: general over frame rates.
	// A result that still arrives after its release point is counted as a missed wait (Reproducible()
	// turns false, Describe says so): the lead is a margin, and a miss is visible.
	inline uint32_t LeadFrames() { return 8; }

	// Source seconds for the monitor's frame-bound mode: the frames elapsed times the source period (the
	// measured rate), never the wall clock. A rate that is unknown (0) holds the time still, a sequence
	// that steps backwards (a seek) holds it and goes on from there. Pure, CPU-tested.
	class SourceTime
	{
	public:
		double Advance(uint64_t sequence, double rateHz)
		{
			if (!have)
			{
				have = true;
				last = sequence;
				return seconds;
			}
			if (sequence > last)
			{
				if (rateHz > 0.0)
					seconds += static_cast<double>(sequence - last) / rateHz;
				last = sequence;
			}
			else if (sequence < last)
				last = sequence;
			return seconds;
		}
		double Seconds() const { return seconds; }
		void Reset() { have = false; last = 0; seconds = 0.0; }

	private:
		bool have = false;
		uint64_t last = 0;
		double seconds = 0.0;
	};

	class Deferred
	{
	public:
		// Every render, before pl_render_image: native copies a hook records are issued by End().
		void Arm() { LedDrive::DeferredCopies::ForThisThread().Arm(); }

		// Every NEW source frame, before the render. `image` is the native, unwarped, not re-based frame.
		void Begin(SourceResolutionMonitor::Monitor& monitor, const pl_frame& image, uint64_t sequence, double sourceRateHz)
		{
			monitor.SetFrameBound(true, LeadFrames());   // idempotent
			time.Advance(sequence, sourceRateHz);
			frame = image;
			frameSequence = sequence;
			pending = true;
			monitor.FrameBegin(frame, sequence, time.Seconds());
		}

		// The source time of the frame Begin() saw last (what AutoFactors / AutoTransition take).
		double Seconds() const { return time.Seconds(); }

		// After the frame's submit. Never throws; the returned decision is for the host's fallback registry.
		FallbackCatalog::Decision End(SourceResolutionMonitor::Monitor& monitor, pl_gpu gpu, pl_dispatch dispatch)
		{
			LedDrive::DeferredCopies& deferred = LedDrive::DeferredCopies::ForThisThread();
			deferred.Flush();
			if (pending)
			{
				pending = false;
				monitor.FrameSubmit(gpu, dispatch, frame, frameSequence);
			}
			// Submit what was just issued (the copies and their fence signals): outside the frame, the batch the
			// next frame starts is then its own. Without it the copies wait for the next frame's flush.
			if (gpu)
				pl_gpu_flush(gpu);
			return FallbackCatalog::NativeReadback(LedDrive::FenceUnavailableReadbacks().load(std::memory_order_relaxed),
				deferred.LateIssued());
		}

	private:
		SourceTime time;
		pl_frame frame{};
		uint64_t frameSequence = 0;
		bool pending = false;
	};
}
