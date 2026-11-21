// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// K8-2 (C4): the camera side of the occlusion / trust filler's binding. One CameraConsumerBinding (OcclusionFiller) over the camera
// link: for the pair just estimated (A = `pairSeq`) it takes camera(A) READY IN TIME (OnTimeRecord, check Full: the P2 epoch, the
// stamp and the seal, so a resync, a gap / hiccup pair or a stale record all refuse it), then P8 of that frame (LabelsFor), and
// hands the host the uniform values. Anything missing is counted per cause and shown (the status row's `late`), the host then runs
// no fill pass: today's field. Off = camera_use_filler off: Update(off) and no read at all. Render thread.
#pragma once

#include "CameraConsumerBinding.h"
#include "CameraLink.h"

#include <VP-V/modules/motion/consumers/CameraFillInterface.h>

#include <cstdint>
#include <functional>

namespace CameraLink
{
	class CameraFillSource : public VpMotion::ICameraFill
	{
	public:
		using LinkProvider = std::function<ICameraLink*()>;

		explicit CameraFillSource(LinkProvider link, bool enabled = false)
			: m_link(std::move(link)), m_binding(CameraConsumer::OcclusionFiller, enabled) {}

		void SetEnabled(bool on) { m_binding.SetEnabled(on); }
		bool Enabled() const { return m_binding.Enabled(); }

		VpMotion::CameraFillOutcome Prepare(uint64_t pairSeq, VpMotion::CameraFillInput& out) override
		{
			out = VpMotion::CameraFillInput();
			if (!m_binding.Enabled())
			{
				m_binding.Update(pairSeq, nullptr, CameraLabelsView());
				return VpMotion::CameraFillOutcome::Off;
			}
			ICameraLink* link = m_link ? m_link() : nullptr;
			std::shared_ptr<const CameraModel::CameraMotion> record;
			CameraLabelsView labels;
			m_lastMiss = OnTimeMiss::NoAheadPair;
			if (link)
			{
				record = link->OnTimeRecord(pairSeq, OnTimeCheck::Full, m_lastMiss);
				if (record && !link->LabelsFor(pairSeq, CameraConsumer::OcclusionFiller, labels))
					labels = CameraLabelsView();
			}
			const BindOutcome o = m_binding.Update(pairSeq, record.get(), labels);
			if (o != BindOutcome::Applied && o != BindOutcome::RepeatedFrame)
			{
				++m_late;
				return o == BindOutcome::NoLabels ? VpMotion::CameraFillOutcome::NoLabels : VpMotion::CameraFillOutcome::NoRecord;
			}
			const CameraBinding& b = m_binding.Current();
			out.labels = b.tex;
			out.gridW = b.constants.gridW;
			out.gridH = b.constants.gridH;
			out.weight = b.constants.weight;
			out.prefer = b.constants.prefer;
			out.absThr = b.constants.absThr;
			out.relThr = b.constants.relThr;
			out.picture[0] = record->picture.left;
			out.picture[1] = record->picture.top;
			out.picture[2] = record->picture.right;
			out.picture[3] = record->picture.bottom;
			return VpMotion::CameraFillOutcome::Applied;
		}

		void NotePassFailed() override { ++m_late; ++m_passFailed; }
		uint64_t PassFailed() const { return m_passFailed; }

		// Frames the fill was wanted but fell back (visible: ConsumerFact::late) and the last on-time miss cause.
		int64_t Late() const { return static_cast<int64_t>(m_late); }
		OnTimeMiss LastMiss() const { return m_lastMiss; }
		const BindingStats& Stats() const { return m_binding.Stats(); }
		double Weight() const { return m_binding.Weight(); }

	private:
		LinkProvider m_link;
		CameraConsumerBinding m_binding;
		uint64_t m_late = 0, m_passFailed = 0;
		OnTimeMiss m_lastMiss = OnTimeMiss::None;
	};
}
