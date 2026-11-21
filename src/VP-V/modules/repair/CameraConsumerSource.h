// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CE lane A: the camera side of the repair-side consumers' binding. One CameraConsumerBinding per consumer kind over the camera
// link: for the source frame N it takes camera(N) READY IN TIME (OnTimeRecord, check Full: the P2 epoch, the stamp and the seal, so
// a resync, a gap / hiccup or a stale record all refuse it), then P8 of that frame (LabelsFor), and hands the host the uniform
// values. Anything missing is counted per kind and shown (the status row's `late`); the host then runs the consumer's uncompensated
// variant: today's output. Off = that kind's camera_use_* switch off: Update(off), no read at all. Render thread writes; the
// counters are relaxed atomics so a status / Config thread may read them (audit S7). The object belongs to the camera extension
// (lane B owns its lifetime: it must outlive every host that holds the pointer ConsumersFor returned; audit N8).
#pragma once

#include <VP-V/modules/motion/estimation/global_model/link/CameraConsumerBinding.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLink.h>
#include <VP-V/modules/repair/CameraConsumerInterface.h>

#include <atomic>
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

		// An invalid kind (out of range or Count) is ignored / Off / zero: it never aliases another kind (audit N2).
		static bool Valid(VpRepair::CameraConsumerKind k)
		{
			const int i = static_cast<int>(k);
			return i >= 0 && i < kKinds;
		}

		void SetEnabled(VpRepair::CameraConsumerKind k, bool on)
		{
			if (Valid(k))
				m_binding[static_cast<int>(k)]->SetEnabled(on);
		}
		bool Enabled(VpRepair::CameraConsumerKind k) const { return Valid(k) && m_binding[static_cast<int>(k)]->Enabled(); }
		bool AnyEnabled() const
		{
			for (int k = 0; k < kKinds; ++k)
				if (m_binding[k]->Enabled())
					return true;
			return false;
		}

		VpRepair::CameraConsumerOutcome Prepare(VpRepair::CameraConsumerKind kind, uint64_t sourceSeq,
			VpRepair::CameraConsumerInput& out, uint64_t pairFrom = 0) override
		{
			out = VpRepair::CameraConsumerInput();
			if (!Valid(kind))
				return VpRepair::CameraConsumerOutcome::Off;
			const int i = static_cast<int>(kind);
			CameraConsumerBinding& binding = *m_binding[i];
			if (!binding.Enabled())
			{
				binding.Update(sourceSeq, nullptr, CameraLabelsView());
				return VpRepair::CameraConsumerOutcome::Off;
			}
			ICameraLink* link = m_link ? m_link() : nullptr;
			std::shared_ptr<const CameraModel::CameraMotion> record;
			CameraLabelsView labels;
			OnTimeMiss miss = OnTimeMiss::NoAheadPair;
			if (link)
			{
				record = link->OnTimeRecord(sourceSeq, OnTimeCheck::Full, miss);
				// An invalid record (the fit did not hold) is never used and LabelsFor is never asked for it: counted, shown as the
				// stale cause ("stale at use"), never silent.
				if (record && !record->valid)
				{
					record.reset();
					miss = OnTimeMiss::Stale;
				}
				// Audit S5: the record's pair must start where the consumer's field starts, else its model vector spans another
				// interval than the field it replaces (a drop / repeat): refused, counted as not the pair.
				if (record && pairFrom != 0 && record->pairFrom != pairFrom)
				{
					record.reset();
					miss = OnTimeMiss::NotThePair;
				}
				if (record && !link->LabelsFor(sourceSeq, ConsumerOf(kind), labels))
					labels = CameraLabelsView();
			}
			m_lastMiss[i].store(miss, std::memory_order_relaxed);
			const BindOutcome o = binding.Update(sourceSeq, record.get(), labels);
			if (o != BindOutcome::Applied && o != BindOutcome::RepeatedFrame)
			{
				m_late[i].fetch_add(1, std::memory_order_relaxed);
				return o == BindOutcome::NoLabels ? VpRepair::CameraConsumerOutcome::NoLabels : VpRepair::CameraConsumerOutcome::NoRecord;
			}
			const CameraBinding& b = binding.Current();
			// Audit N1: the texture's own grid (labelsFloats) is what the consumers compare with their field's grid; where it is
			// known and differs from the record's grid the labels are unusable (counted, today's output).
			const int texW = b.labelsFloats[0] > 0 ? b.labelsFloats[0] : b.constants.gridW;
			const int texH = b.labelsFloats[1] > 0 ? b.labelsFloats[1] : b.constants.gridH;
			if (texW != b.constants.gridW || texH != b.constants.gridH)
			{
				m_late[i].fetch_add(1, std::memory_order_relaxed);
				return VpRepair::CameraConsumerOutcome::NoLabels;
			}
			out.labels = b.tex;
			out.gridW = texW;
			out.gridH = texH;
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
			if (!Valid(kind))
				return;
			const int i = static_cast<int>(kind);
			m_late[i].fetch_add(1, std::memory_order_relaxed);
			m_passFailed[i].fetch_add(1, std::memory_order_relaxed);
		}

		// Frames the consumer was wanted but fell back (visible: ConsumerFact::late) and the last on-time miss cause. A grid mismatch
		// is counted in late; read the status label as "pass failed or grid mismatch" (audit N7).
		int64_t Late(VpRepair::CameraConsumerKind k) const
		{
			return Valid(k) ? static_cast<int64_t>(m_late[static_cast<int>(k)].load(std::memory_order_relaxed)) : 0;
		}
		uint64_t PassFailed(VpRepair::CameraConsumerKind k) const
		{
			return Valid(k) ? m_passFailed[static_cast<int>(k)].load(std::memory_order_relaxed) : 0;
		}
		OnTimeMiss LastMiss(VpRepair::CameraConsumerKind k) const
		{
			return Valid(k) ? m_lastMiss[static_cast<int>(k)].load(std::memory_order_relaxed) : OnTimeMiss::NoAheadPair;
		}
		double Weight(VpRepair::CameraConsumerKind k) const { return Valid(k) ? m_binding[static_cast<int>(k)]->Weight() : 0.0; }
		const BindingStats& Stats(VpRepair::CameraConsumerKind k) const { return m_binding[Valid(k) ? static_cast<int>(k) : 0]->Stats(); }

	private:
		LinkProvider m_link;
		std::unique_ptr<CameraConsumerBinding> m_binding[kKinds];
		std::atomic<uint64_t> m_late[kKinds] = {};
		std::atomic<uint64_t> m_passFailed[kKinds] = {};
		std::atomic<OnTimeMiss> m_lastMiss[kKinds] = {};
	};
}
