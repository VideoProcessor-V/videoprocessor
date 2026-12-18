// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/PassTimerInbox.h>   // the motion jobs' posted timings (the one host call in LibplaceboVideoRenderer drains it)
#include <VP-V/core/PassTimers.h>
#include <VP-V/core/ShaderCompileCounter.h>   // L2 stage A: names the pass that compiled a shader on the render thread
#include <VP-V/core/GpuAttributionPl.h>   // compute-once detector 3: pass owners (only while VP_DEBUG_COMPUTE_ONCE is on)

#include <libplacebo/renderer.h>

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <thread>

// Efficiency timer plan (audit 2026-10-24 section 4): the renderer side of VP-V/core/PassTimers.h.
// The host gets one-line call sites only (vp-host-call-sites-only):
//   BeginFrame()            once per main refresh: decides whether this refresh is timed (1 in N)
//   Install(params)         chains a libplacebo info_callback (any existing one still runs) that
//                           adds each pass's `pass->last` (libplacebo's latest COMPLETED measurement
//                           of that pass: no wait, no flush) under the pass's description
//   CpuBegin / CpuMark      the RenderLocked CPU split; waits (vblank, present) are Kind::CpuWait
//   AddCpu                  a separately timed CPU interval (upload, an extra's vblank wait)
//   DueReadout(now)         the readout every intervalSeconds while frames are timed (the host logs
//                           it; the Ctrl+Alt+D bundle's log excerpt carries it)
// Off the timed refreshes every call returns at once, EXCEPT the shader-compile attribution (L2 stage A): when a
// ShaderCompileCounter is attached, Install chains the callback while the counter's frame window is open and the callback
// charges each pass's cache growth to the pass (one pl_cache read per pass; the timing work still runs only on timed refreshes).
// Nothing here changes a pixel.
namespace PassTimerHook
{
	class Hook
	{
	public:
		PassTimers::Accumulator acc;
		PassTimers::Sampler sampler{ 8 };
		double intervalSeconds = 30.0;

		// The renderer's counter and its pl_cache (the host calls this once; both outlive the hook).
		void AttachCompileCounter(ShaderCompileCounter* counter, pl_cache cache)
		{
			compileCounter = counter;
			compileCache = cache;
		}

		bool BeginFrame()
		{
			ServeReadoutRequest();
			sampling = sampler.Take(frames++);
			// Compute-once pass attribution times every refresh while it is on (one flag load when off).
			if (ComputeOnce::Enabled())
			{
				sampling = true;
				GpuAttribution::Global().NoteFrame();
			}
			if (sampling)
				++timedFrames;
			return sampling;
		}
		bool Sampling() const { return sampling; }

		// Chains this hook in front of the params' callback for this render call.
		void Install(pl_render_params& params)
		{
			const bool attribute = compileCounter && compileCounter->WindowOpen();
			if (!sampling && !attribute)
				return;
			if (params.info_callback == &Callback && params.info_priv == this)
				return;
			chainCallback = params.info_callback;
			chainPriv = params.info_priv;
			params.info_callback = &Callback;
			params.info_priv = this;
		}

		static void Callback(void* priv, const struct pl_render_info* info)
		{
			Hook* self = static_cast<Hook*>(priv);
			if (!self)
				return;
			if (self->compileCounter && self->compileCounter->WindowOpen())
				self->compileCounter->NotePass(self->compileCache, info);
			if (self->sampling && info && info->pass && info->pass->shader)
				self->acc.AddGpuPassNs(info->pass->shader->description, info->pass->last);
			if (self->sampling)
				GpuAttribution::NoteRenderPass(info);
			if (self->chainCallback)
				self->chainCallback(self->chainPriv, info);
		}

		static double NowMs()
		{
			static const double perMs = []() {
				LARGE_INTEGER f{
				};
				QueryPerformanceFrequency(&f);
				return f.QuadPart > 0 ? static_cast<double>(f.QuadPart) / 1000.0 : 1.0;
			}();
			LARGE_INTEGER t{};
			QueryPerformanceCounter(&t);
			return static_cast<double>(t.QuadPart) / perMs;
		}
		void CpuBegin() { if (sampling) split.Begin(NowMs()); }
		void CpuMark(const char* name, PassTimers::Kind kind) { if (sampling) split.Mark(acc, name, kind, NowMs()); }
		void CpuEnd() { split.End(); }
		void AddCpu(const char* name, PassTimers::Kind kind, double ms) { if (sampling) acc.Add(kind, name, ms); }
		// Completed GPU timers collected elsewhere (DejudderWarp's polled pass timers): each entry
		// is one sample of "<prefix><description>". They are only produced on timed refreshes.
		void AddGpuGroups(const char* prefix, const std::map<std::string, double>& ms)
		{
			for (const auto& kv : ms)
				acc.Add(PassTimers::Kind::GpuGroup, std::string(prefix) + kv.first, kv.second);
		}

		// The readout when due (empty otherwise); the statistics restart after each readout so
		// every readout covers its own interval.
		std::string DueReadout(double nowSeconds, size_t maxLines = 8)
		{
			if (timedFrames == 0 || acc.Empty())
				return std::string();
			if (!std::isfinite(nowSeconds))
				return std::string();
			if (lastReadout < 0.0 || !std::isfinite(lastReadout) || nowSeconds < lastReadout)
			{
				lastReadout = nowSeconds;
				return std::string();
			}
			if (nowSeconds - lastReadout < intervalSeconds)
				return std::string();
			lastReadout = nowSeconds;
			std::string text = acc.Readout(sampler.EveryN(), maxLines);
			acc.Clear();
			timedFrames = 0;
			return text;
		}

		// CF-D C (tools): a full readout for the bench (VpScaleRender, module command pass_timers/readout). The statistics map is only touched on
		// the render thread, so another thread posts a request and BeginFrame (render thread) formats it; the statistics are NOT cleared. Returns
		// the Readout text, or empty when no refresh served the request within timeoutMs (the caller must treat that as a failure).
		std::string RequestReadout(unsigned timeoutMs)
		{
			const uint32_t ticket = readoutRequested.fetch_add(1, std::memory_order_acq_rel) + 1;
			std::unique_lock<std::mutex> lock(readoutMutex);
			const auto servedReached = [this, ticket]() noexcept {
				return static_cast<int32_t>(readoutServed.load(std::memory_order_acquire) - ticket) >= 0;
			};
			if (!readoutCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), servedReached))
				return std::string();
			return readoutText;
		}

	private:
		void ServeReadoutRequest()
		{
			const uint32_t want = readoutRequested.load(std::memory_order_acquire);
			if (want == readoutServed.load(std::memory_order_acquire))
				return;
			const std::string text = acc.Readout(sampler.EveryN(), (std::numeric_limits<size_t>::max)());
			{
				std::lock_guard<std::mutex> guard(readoutMutex);
				readoutText = text;
				readoutServed.store(want, std::memory_order_release);
			}
			readoutCv.notify_all();
		}
		std::atomic<uint32_t> readoutRequested{ 0 };
		std::atomic<uint32_t> readoutServed{ 0 };
		std::mutex readoutMutex;
		std::condition_variable readoutCv;
		std::string readoutText;
		ShaderCompileCounter* compileCounter = nullptr;
		pl_cache compileCache = nullptr;
		void (*chainCallback)(void*, const struct pl_render_info*) = nullptr;
		void* chainPriv = nullptr;
		PassTimers::CpuSplit split;
		uint64_t frames = 0;
		uint64_t timedFrames = 0;
		double lastReadout = -1.0;
		bool sampling = false;
	};
}
