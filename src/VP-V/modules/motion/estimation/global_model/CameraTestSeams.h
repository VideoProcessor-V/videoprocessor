// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Test-only seams for the global camera model and link subsystems (Package D; mirrors repair/CameraPassFailSeam.h).
// Every seam is inert in production: unarmed, each site executes at most one relaxed atomic load (zero behaviour
// change, zero atomic writes, zero locks). Tests arm a seam through an RAII Scoped* guard so armed state can never
// leak across tests even on assertion failure. Pure C++14, camera-type-free, no Windows headers.

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace CameraModel
{
	namespace CameraTestSeams
	{
		// ---- Seam 1: CameraLabelFill::ReadFitField pre-reread hook -------------------------------------------------------
		// Fires right after DecodeFitFieldPod succeeds and before ReadFitField re-reads the fit-field slot and P7 stamp
		// (CameraLabelFill.cpp). Lets a unit test deterministically recycle or stamp-drift the slot mid-read.
		using ReadFitFieldHookFn = void(*)(uint64_t seq, void* ctx);

		struct ReadFitFieldHookSlot
		{
			ReadFitFieldHookFn fn = nullptr;
			void* ctx = nullptr;
		};

		inline std::atomic<const ReadFitFieldHookSlot*>& ReadFitFieldHookPtr()
		{
			static std::atomic<const ReadFitFieldHookSlot*> ptr{ nullptr };
			return ptr;
		}

		inline void OnReadFitFieldBeforeReread(uint64_t seq)
		{
			if (const ReadFitFieldHookSlot* s = ReadFitFieldHookPtr().load(std::memory_order_relaxed))
			{
				std::atomic_thread_fence(std::memory_order_acquire);
				if (s->fn)
					s->fn(seq, s->ctx);
			}
		}

		class ScopedReadFitFieldHook
		{
		public:
			ScopedReadFitFieldHook(ReadFitFieldHookFn fn, void* ctx)
				: m_slot{ fn, ctx }
				, m_prev(ReadFitFieldHookPtr().exchange(&m_slot, std::memory_order_acq_rel))
			{
			}
			~ScopedReadFitFieldHook()
			{
				ReadFitFieldHookPtr().store(m_prev, std::memory_order_release);
			}
			ScopedReadFitFieldHook(const ScopedReadFitFieldHook&) = delete;
			ScopedReadFitFieldHook& operator=(const ScopedReadFitFieldHook&) = delete;

		private:
			ReadFitFieldHookSlot m_slot;
			const ReadFitFieldHookSlot* m_prev = nullptr;
		};

		// ---- Seam 2: CameraLane::Build fit-field slot-size override ------------------------------------------------------
		// 0 = unarmed (use the declared Node::bufferBytes unchanged). Non-zero = test-only override for the fit-field slot
		// size (bytes) seen by CameraLane::Build, allowing deterministic testing of the WorstCaseFitFieldPodBytes startup
		// check and exact-boundary slot sizing (CameraLane.cpp).
		inline std::atomic<size_t>& FitFieldSlotBytesOverride()
		{
			static std::atomic<size_t> bytes{ 0 };
			return bytes;
		}

		inline size_t TakeFitFieldSlotBytesOverride()
		{
			return FitFieldSlotBytesOverride().load(std::memory_order_relaxed);
		}

		class ScopedFitFieldSlotBytesOverride
		{
		public:
			explicit ScopedFitFieldSlotBytesOverride(size_t bytes)
				: m_prev(FitFieldSlotBytesOverride().exchange(bytes, std::memory_order_acq_rel))
			{
			}
			~ScopedFitFieldSlotBytesOverride()
			{
				FitFieldSlotBytesOverride().store(m_prev, std::memory_order_release);
			}
			ScopedFitFieldSlotBytesOverride(const ScopedFitFieldSlotBytesOverride&) = delete;
			ScopedFitFieldSlotBytesOverride& operator=(const ScopedFitFieldSlotBytesOverride&) = delete;

		private:
			size_t m_prev = 0;
		};

		// ---- Seam 3: MotionAhead::Producer R3 luma-attach observer -------------------------------------------------------
		// Counts AttachCameraLuma outcomes (attached / skipped no luma / skipped size mismatch) while armed. Unarmed in
		// production: one relaxed atomic load reading false (zero atomic RMW, zero behaviour change).
		enum class ProducerLumaOutcome : int
		{
			Attached = 0,
			SkippedNoLuma,
			SkippedSizeMismatch,
			Count
		};

		struct ProducerLumaAttachState
		{
			std::atomic<bool> armed{ false };
			std::atomic<uint64_t> counts[static_cast<int>(ProducerLumaOutcome::Count)];
		};

		inline ProducerLumaAttachState& ProducerLumaAttach()
		{
			static ProducerLumaAttachState s;
			return s;
		}

		inline void NoteProducerLumaAttach(ProducerLumaOutcome o)
		{
			ProducerLumaAttachState& s = ProducerLumaAttach();
			if (s.armed.load(std::memory_order_relaxed))
				s.counts[static_cast<int>(o)].fetch_add(1, std::memory_order_relaxed);
		}

		class ScopedProducerLumaAttachObserver
		{
		public:
			ScopedProducerLumaAttachObserver()
			{
				ProducerLumaAttachState& s = ProducerLumaAttach();
				for (int i = 0; i < static_cast<int>(ProducerLumaOutcome::Count); ++i)
					s.counts[i].store(0, std::memory_order_relaxed);
				s.armed.store(true, std::memory_order_release);
			}
			~ScopedProducerLumaAttachObserver()
			{
				ProducerLumaAttach().armed.store(false, std::memory_order_release);
			}
			uint64_t Count(ProducerLumaOutcome o) const
			{
				return ProducerLumaAttach().counts[static_cast<int>(o)].load(std::memory_order_acquire);
			}
			ScopedProducerLumaAttachObserver(const ScopedProducerLumaAttachObserver&) = delete;
			ScopedProducerLumaAttachObserver& operator=(const ScopedProducerLumaAttachObserver&) = delete;
		};

		// ---- Seam 4: PhotometricVerdict call counter ---------------------------------------------------------------------
		// Unarmed in production: one relaxed atomic load reading false (zero atomic RMW, zero behaviour change).
		// Armed by ScopedVerdictCallCounter: counts every invocation of CameraModel::PhotometricVerdict().
		struct VerdictCounterState
		{
			std::atomic<bool> armed{ false };
			std::atomic<uint64_t> calls{ 0 };
		};

		inline VerdictCounterState& VerdictCounter()
		{
			static VerdictCounterState s;
			return s;
		}

		inline void NotePhotometricVerdictCall()
		{
			VerdictCounterState& s = VerdictCounter();
			if (s.armed.load(std::memory_order_relaxed))
				s.calls.fetch_add(1, std::memory_order_relaxed);
		}

		class ScopedVerdictCallCounter
		{
		public:
			ScopedVerdictCallCounter()
			{
				VerdictCounterState& s = VerdictCounter();
				s.calls.store(0, std::memory_order_relaxed);
				s.armed.store(true, std::memory_order_release);
			}
			~ScopedVerdictCallCounter()
			{
				VerdictCounter().armed.store(false, std::memory_order_release);
			}
			uint64_t Calls() const
			{
				return VerdictCounter().calls.load(std::memory_order_acquire);
			}
			ScopedVerdictCallCounter(const ScopedVerdictCallCounter&) = delete;
			ScopedVerdictCallCounter& operator=(const ScopedVerdictCallCounter&) = delete;
		};

		// ---- Seams 5 & 6: GEM-136 compose-failure sites (GlobalModelFit inverse check & PhotometricRefine step) ---------
		// Mirrors repair/CameraPassFailSeam.h: arm one site to deterministically fail the next N Compose() normalisations
		// at that call site. Unarmed in production: one relaxed atomic load reading 0 (zero behaviour change).
		enum class ComposeFailSite : int
		{
			GlobalModelFitInverse = 0,   // GlobalModelFit.cpp: Finish() backward inverse check Compose(B, model, &composeOk)
			PhotometricRefineStep,       // PhotometricRefine.cpp: Gauss-Newton update Compose(p, Si, &composeOk)
			Count
		};

		inline std::atomic<int>& ComposeFailArmed(ComposeFailSite s)
		{
			static std::atomic<int> armed[static_cast<int>(ComposeFailSite::Count)];
			return armed[static_cast<int>(s)];
		}

		inline void FailNextCompose(ComposeFailSite s, int count = 1)
		{
			ComposeFailArmed(s).store(count, std::memory_order_release);
		}

		inline bool TakeComposeFail(ComposeFailSite s)
		{
			std::atomic<int>& a = ComposeFailArmed(s);
			int n = a.load(std::memory_order_relaxed);
			while (n > 0)
				if (a.compare_exchange_weak(n, n - 1, std::memory_order_acq_rel, std::memory_order_relaxed))
					return true;
			return false;
		}

		class ScopedComposeFail
		{
		public:
			explicit ScopedComposeFail(ComposeFailSite site, int count = 1)
				: m_site(site)
				, m_prev(ComposeFailArmed(site).exchange(count, std::memory_order_acq_rel))
			{
			}
			~ScopedComposeFail()
			{
				ComposeFailArmed(m_site).store(m_prev, std::memory_order_release);
			}
			ScopedComposeFail(const ScopedComposeFail&) = delete;
			ScopedComposeFail& operator=(const ScopedComposeFail&) = delete;

		private:
			ComposeFailSite m_site;
			int m_prev = 0;
		};
	}
}
