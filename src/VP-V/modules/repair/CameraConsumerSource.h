// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CE lane A: the camera side of the repair-side consumers' binding. One CameraConsumerBinding per consumer kind over the camera
// link: for the source frame N it takes camera(N) READY IN TIME (OnTimeRecord, check Full: the P2 epoch, the stamp and the seal, so
// a resync, a gap / hiccup or a stale record all refuse it), then P8 of that frame (LabelsFor), and hands the host the uniform
// values. Anything missing is counted per kind and shown (the status row's `late`); the host then runs the consumer's uncompensated
// variant: today's output. Off = that kind's camera_use_* switch off: Update(off), no read at all. Render thread.
#pragma once

#include <VP-V/modules/motion/estimation/global_model/link/CameraConsumerBinding.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLink.h>
#include <VP-V/modules/repair/CameraConsumerInterface.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

namespace CameraLink
{
	class CameraConsumerSource : public VpRepair::ICameraConsumer
	{
	public:
		using LinkProvider = std::function<ICameraLink*()>;
		static constexpr int kKinds = static_cast<int>(VpRepair::CameraConsumerKind::Count);

		explicit CameraConsumerSource(LinkProvider link)
			: m_link(std::move(link))
		{
			for (int k = 0; k < kKinds; ++k)
				m_binding[k].reset(new CameraConsumerBinding(ConsumerOf(static_cast<VpRepair::CameraConsumerKind>(k)), false));
		}

		static CameraConsumer ConsumerOf(VpRepair::CameraConsumerKind k)
		{
			switch (k)
			{
			case VpRepair::CameraConsumerKind::GrainMap: return CameraConsumer::GrainMap;
			case VpRepair::CameraConsumerKind::DetailPulse: return CameraConsumer::DetailPulse;
			case VpRepair::CameraConsumerKind::TextureRestore: return CameraConsumer::TextureRestore;
			case VpRepair::CameraConsumerKind::DitherVectors: return CameraConsumer::DitherVectors;
			default: return CameraConsumer::Debander;
			}
		}

		void SetEnabled(VpRepair::CameraConsumerKind k, bool on) { m_binding[Index(k)]->SetEnabled(on); }
		bool Enabled(VpRepair::CameraConsumerKind k) const { return m_binding[Index(k)]->Enabled(); }
		bool AnyEnabled() const
		{
			for (int k = 0; k < kKinds; ++k)
				if (m_binding[k]->Enabled())
					return true;
			return false;
		}

		VpRepair::CameraConsumerOutcome Prepare(VpRepair::CameraConsumerKind kind, uint64_t sourceSeq,
			VpRepair::CameraConsumerInput& out) override
		{
			out = VpRepair::CameraConsumerInput();
			const int i = Index(kind);
			CameraConsumerBinding& binding = *m_binding[i];
			if (!binding.Enabled())
			{
				binding.Update(sourceSeq, nullptr, CameraLabelsView());
				return VpRepair::CameraConsumerOutcome::Off;
			}
			ICameraLink* link = m_link ? m_link() : nullptr;
			std::shared_ptr<const CameraModel::CameraMotion> record;
			CameraLabelsView labels;
			m_lastMiss[i] = OnTimeMiss::NoAheadPair;
			if (link)
			{
				record = link->OnTimeRecord(sourceSeq, OnTimeCheck::Full, m_lastMiss[i]);
				if (record && !link->LabelsFor(sourceSeq, ConsumerOf(kind), labels))
					labels = CameraLabelsView();
			}
			const BindOutcome o = binding.Update(sourceSeq, record.get(), labels);
			if (o != BindOutcome::Applied && o != BindOutcome::RepeatedFrame)
			{
				++m_late[i];
				return o == BindOutcome::NoLabels ? VpRepair::CameraConsumerOutcome::NoLabels : VpRepair::CameraConsumerOutcome::NoRecord;
			}
			const CameraBinding& b = binding.Current();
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
			return VpRepair::CameraConsumerOutcome::Applied;
		}

		void NotePassFailed(VpRepair::CameraConsumerKind kind) override
		{
			const int i = Index(kind);
			++m_late[i];
			++m_passFailed[i];
		}

		// Frames the consumer was wanted but fell back (visible: ConsumerFact::late) and the last on-time miss cause.
		int64_t Late(VpRepair::CameraConsumerKind k) const { return static_cast<int64_t>(m_late[Index(k)]); }
		uint64_t PassFailed(VpRepair::CameraConsumerKind k) const { return m_passFailed[Index(k)]; }
		OnTimeMiss LastMiss(VpRepair::CameraConsumerKind k) const { return m_lastMiss[Index(k)]; }
		double Weight(VpRepair::CameraConsumerKind k) const { return m_binding[Index(k)]->Weight(); }
		const BindingStats& Stats(VpRepair::CameraConsumerKind k) const { return m_binding[Index(k)]->Stats(); }

	private:
		static int Index(VpRepair::CameraConsumerKind k)
		{
			const int i = static_cast<int>(k);
			return i < 0 || i >= kKinds ? kKinds - 1 : i;
		}

		LinkProvider m_link;
		std::unique_ptr<CameraConsumerBinding> m_binding[kKinds];
		uint64_t m_late[kKinds] = {};
		uint64_t m_passFailed[kKinds] = {};
		OnTimeMiss m_lastMiss[kKinds] = {};
	};
}
