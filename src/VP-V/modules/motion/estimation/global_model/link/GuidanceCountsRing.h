// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Camera link (K4-4): the 16 B guidance-counts readback (CameraGuidanceCounts(), 1x1 rgba32f) through a small ring of
// host-mapped buffers, in the shape of the field readback ring: pl_tex_download into the buffer, completion tested ONLY with
// pl_buf_poll(gpu, buf, 0); never blocks. A full ring drops the request (the pair is judged without counts: visible as an
// unjudged pair). Render thread only.
#pragma once

#include "GuidanceScheduler.h"
#include <VP-V/modules/drive/led_measure/NativeCopyReadback.h>

#include <libplacebo/gpu.h>

#include <vector>

namespace CameraLink
{
	class GuidanceCountsRing : public IGuidanceCountsSource
	{
	public:
		GuidanceCountsRing(pl_gpu gpu, int entries = 4, pl_log log = nullptr);
		~GuidanceCountsRing() override;
		GuidanceCountsRing(const GuidanceCountsRing&) = delete;
		GuidanceCountsRing& operator=(const GuidanceCountsRing&) = delete;

		bool Request(uint64_t pairSeq, pl_tex counts) override;
		size_t Poll(std::vector<Done>& out) override;
		void Clear() override;
		uint64_t Dropped() const { return m_dropped; }
		// Readbacks that reported an error (not "still drawing"). Each one is also delivered by Poll as a Done with
		// failed = true and no counts, so the scheduler judges the pair and shows the failure (StatusLines).
		uint64_t Failed() const { return m_failed; }

	private:
		struct Entry;
		void Fail(Done& d, Entry* e, unsigned long hr);
		struct Entry { pl_buf buf = nullptr; bool busy = false; bool draining = false; bool native = false; uint64_t seq = 0; };
		pl_gpu m_gpu;
		pl_log m_log;
		std::unique_ptr<NativeCopyReadback> m_native;   // D3D11: no buffer transfers there (NativeCopyReadback.h)
		bool m_nativeTried = false;
		std::vector<Entry> m_entries;
		uint64_t m_dropped = 0;
		uint64_t m_failed = 0;
		bool m_failureLogged = false;
	};
}
