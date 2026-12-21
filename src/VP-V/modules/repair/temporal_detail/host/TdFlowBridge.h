// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Wave D (Pack #1 + #1B): 2-slot identity-keyed GPU bridge from P2 NVOF FlowView
// (and CPU CellMotionField fallback) to Temporal Detail's 16-px RGBA32F motion textures.
//
// Design invariants:
//   - Strictly 2 persistent textures (slot 0 = prev, slot 1 = next) — 0 net VRAM growth
//     versus the replaced prevCpuVecTex / nextCpuVecTex pair.
//   - All textures allocated solely through Gpu::Detail::EnsureTex (never raw pl_tex_create).
//   - Canonical C++14 SlotKey (memcpy double bits, -0.0 -> +0.0, NaN/Inf rejected visibly).
//   - Any-thread MarkDirty() atomic flag consumed via exchange(false, acq_rel) on render thread.
//   - InvalidateSlot() called before any CPU fallback upload so cached P2 keys never alias CPU data.
//   - Device-owner and deviceGeneration safe teardown (never destroys textures on mismatched pl_gpu).
//   - Honors VramUsers shedding strictly on VpSkeleton::kUserTemporalDetail (never kUserMotionMatcher).

#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/motion/estimation/FlowToField.h>
#include <VP-V/modules/motion/estimation/MotionSampleMeta.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace TdV2
{
	class TdFlowBridge
	{
	public:
		static constexpr int kSlotPrev = 0;
		static constexpr int kSlotNext = 1;
		static constexpr int kNumSlots = 2;

		struct SlotKey
		{
			uint64_t from = 0;
			uint64_t to = 0;
			uint64_t fieldEra = 0;
			uint64_t deviceGeneration = 0;
			int srcW = 0;
			int srcH = 0;
			int targetBlockPx = 0;
			int gridW = 0;
			int gridH = 0;
			uint64_t trustTolBits = 0;
			uint64_t enginePxToSourceXBits = 0;
			uint64_t enginePxToSourceYBits = 0;
			uint64_t blockSizeXBits = 0;
			uint64_t blockSizeYBits = 0;
			uint64_t rawUnitsBits = 0;
			bool backward = false;
			bool isCameraStream = false;

			bool operator==(const SlotKey& o) const noexcept
			{
				return from == o.from &&
					to == o.to &&
					fieldEra == o.fieldEra &&
					deviceGeneration == o.deviceGeneration &&
					srcW == o.srcW &&
					srcH == o.srcH &&
					targetBlockPx == o.targetBlockPx &&
					gridW == o.gridW &&
					gridH == o.gridH &&
					trustTolBits == o.trustTolBits &&
					enginePxToSourceXBits == o.enginePxToSourceXBits &&
					enginePxToSourceYBits == o.enginePxToSourceYBits &&
					blockSizeXBits == o.blockSizeXBits &&
					blockSizeYBits == o.blockSizeYBits &&
					rawUnitsBits == o.rawUnitsBits &&
					backward == o.backward &&
					isCameraStream == o.isCameraStream;
			}
			bool operator!=(const SlotKey& o) const noexcept { return !(*this == o); }
		};

		struct ResolvedSlot
		{
			pl_tex tex = nullptr;
			bool ok = false;
			bool cacheHit = false;
			bool hasFbError = false;
			int cellsW = 0;
			int cellsH = 0;
			const char* reason = "";
		};

		struct Stats
		{
			uint64_t cacheHits = 0;
			uint64_t cacheMisses = 0;
			uint64_t uploadFailures = 0;
			uint64_t invalidations = 0;
			uint64_t vramSheds = 0;
			uint64_t cpuFallbackUploads = 0;
		};

		static bool CanonicalDoubleBits(double v, uint64_t& outBits) noexcept
		{
			if (!std::isfinite(v))
				return false;
			if (v == 0.0)
				v = 0.0; // Canonicalize -0.0 -> +0.0.
			std::memcpy(&outBits, &v, sizeof(outBits));
			return true;
		}

		static bool MakeKey(
			const VpMotion::FlowView& fv,
			uint64_t fieldEra,
			uint64_t deviceGeneration,
			bool backward,
			bool isCameraStream,
			float trustTolEnginePx,
			int srcW,
			int srcH,
			int targetBlockPx,
			SlotKey& outKey,
			const char** outReason = nullptr) noexcept
		{
			outKey = SlotKey{};
			auto fail = [outReason](const char* why) -> bool {
				if (outReason != nullptr)
					*outReason = why;
				return false;
			};

			if (srcW <= 0 || srcH <= 0 || targetBlockPx <= 0 || fv.gridW <= 0 || fv.gridH <= 0)
				return fail("invalid dimensions");
			if (!std::isfinite(trustTolEnginePx) || trustTolEnginePx <= 0.0f)
				return fail("invalid trust tolerance");
			if (!std::isfinite(fv.rawUnitsPerEnginePx) || fv.rawUnitsPerEnginePx <= 0.0)
				return fail("invalid raw units");
			if (!std::isfinite(fv.enginePxToSource) || fv.enginePxToSource <= 0.0)
				return fail("invalid engine scale x");
			if (!std::isfinite(fv.blockSize) || fv.blockSize <= 0.0)
				return fail("invalid block size x");

			// Reject NaN/Inf on optional Y axes; canonicalize unset (0.0) to X axis to match FlowToField.h.
			if (!std::isfinite(fv.enginePxToSourceY) || fv.enginePxToSourceY < 0.0)
				return fail("invalid engine scale y");
			if (!std::isfinite(fv.blockSizeY) || fv.blockSizeY < 0.0)
				return fail("invalid block size y");
			const double effScaleY = (fv.enginePxToSourceY > 0.0) ? fv.enginePxToSourceY : fv.enginePxToSource;
			const double effBlockY = (fv.blockSizeY > 0.0) ? fv.blockSizeY : fv.blockSize;

			SlotKey k{};
			k.from = fv.from;
			k.to = fv.to;
			k.fieldEra = fieldEra;
			k.deviceGeneration = deviceGeneration;
			k.srcW = srcW;
			k.srcH = srcH;
			k.targetBlockPx = targetBlockPx;
			k.gridW = fv.gridW;
			k.gridH = fv.gridH;
			k.backward = backward;
			k.isCameraStream = isCameraStream;
			if (!CanonicalDoubleBits(static_cast<double>(trustTolEnginePx), k.trustTolBits) ||
				!CanonicalDoubleBits(fv.enginePxToSource, k.enginePxToSourceXBits) ||
				!CanonicalDoubleBits(effScaleY, k.enginePxToSourceYBits) ||
				!CanonicalDoubleBits(fv.blockSize, k.blockSizeXBits) ||
				!CanonicalDoubleBits(effBlockY, k.blockSizeYBits) ||
				!CanonicalDoubleBits(fv.rawUnitsPerEnginePx, k.rawUnitsBits))
			{
				return fail("non-finite key field");
			}
			outKey = k;
			if (outReason != nullptr)
				*outReason = "";
			return true;
		}

		// Any-thread safe invalidation signal; consumed at the start of the next render-thread call.
		void MarkDirty() noexcept
		{
			dirty_.store(true, std::memory_order_release);
		}

		void Invalidate() noexcept
		{
			for (Slot& s : slots_)
			{
				s.valid = false;
				s.hasFbError = false;
			}
			++stats_.invalidations;
		}

		void InvalidateSlot(int slotIndex) noexcept
		{
			if (slotIndex < 0 || slotIndex >= kNumSlots)
				return;
			slots_[static_cast<size_t>(slotIndex)].valid = false;
			slots_[static_cast<size_t>(slotIndex)].hasFbError = false;
		}

		void Release(pl_gpu gpu) noexcept
		{
			const bool canDestroy = (gpu != nullptr) && (ownerGpu_ == nullptr || ownerGpu_ == gpu);
			for (Slot& s : slots_)
			{
				if (canDestroy && s.tex != nullptr)
					pl_tex_destroy(gpu, &s.tex);
				else
					s.tex = nullptr;
				s.valid = false;
				s.hasFbError = false;
				s.cellsW = 0;
				s.cellsH = 0;
				s.key = SlotKey{};
			}
			ownerGpu_ = nullptr;
			++deviceGeneration_;
		}

		uint64_t AllocatedBytes() const noexcept
		{
			uint64_t total = 0u;
			for (const Slot& s : slots_)
				total += VpSkeleton::TexBytesOf(s.tex);
			return total;
		}

		uint64_t DeviceGeneration() const noexcept { return deviceGeneration_; }
		pl_gpu OwnerGpu() const noexcept { return ownerGpu_; }
		const Stats& GetStats() const noexcept { return stats_; }
		bool IsSlotValid(int slotIndex) const noexcept
		{
			return slotIndex >= 0 && slotIndex < kNumSlots &&
				slots_[static_cast<size_t>(slotIndex)].valid &&
				slots_[static_cast<size_t>(slotIndex)].tex != nullptr;
		}

		// Sheds ONLY when VpSkeleton::kUserTemporalDetail is shed (never kUserMotionMatcher).
		bool IsVramShed(const void* vramHost = nullptr) const noexcept
		{
			return VpSkeleton::VramUsers::Instance().IsShed(VpSkeleton::kUserTemporalDetail, vramHost);
		}

		// Resolves one slot from a render-thread FlowView lease without retaining any FlowView pointers.
		ResolvedSlot ResolveFlowSlot(
			pl_gpu gpu,
			pl_fmt fmtRGBA32,
			int slotIndex,
			const VpMotion::FlowView& fv,
			uint64_t fieldEra,
			bool backward,
			bool isCameraStream,
			float trustTolEnginePx,
			int srcW,
			int srcH,
			int targetBlockPx,
			const void* vramHost = nullptr)
		{
			ResolvedSlot out{};
			if (slotIndex < 0 || slotIndex >= kNumSlots)
			{
				out.reason = "invalid slot";
				return out;
			}
			if (gpu == nullptr || fmtRGBA32 == nullptr)
			{
				out.reason = "no gpu";
				return out;
			}

			SyncDevice(gpu);
			ConsumeDirty();

			if (IsVramShed(vramHost))
			{
				Release(gpu);
				++stats_.vramSheds;
				out.reason = "vram-shed";
				return out;
			}

			const char* keyWhy = "";
			SlotKey key{};
			if (!MakeKey(fv, fieldEra, deviceGeneration_, backward, isCameraStream,
				trustTolEnginePx, srcW, srcH, targetBlockPx, key, &keyWhy))
			{
				out.reason = keyWhy;
				return out;
			}

			Slot& slot = slots_[static_cast<size_t>(slotIndex)];
			if (slot.valid && slot.tex != nullptr && slot.key == key)
			{
				++stats_.cacheHits;
				out.tex = slot.tex;
				out.ok = true;
				out.cacheHit = true;
				out.hasFbError = slot.hasFbError;
				out.cellsW = slot.cellsW;
				out.cellsH = slot.cellsH;
				return out;
			}

			++stats_.cacheMisses;
			int cw = 0;
			int ch = 0;
			bool hasFb = false;
			const char* resampleWhy = "";
			if (!VpMotion::ResampleFlowViewToRgbaField(
				fv, backward, trustTolEnginePx, srcW, srcH, targetBlockPx,
				slot.rgbaScratch, cw, ch, &hasFb, &resampleWhy))
			{
				slot.valid = false;
				slot.hasFbError = false;
				out.reason = (resampleWhy != nullptr && resampleWhy[0] != '\0') ? resampleWhy : "resample-failed";
				return out;
			}

			const size_t expected = static_cast<size_t>(cw) * static_cast<size_t>(ch) * 4u;
			if (slot.rgbaScratch.size() != expected ||
				!Gpu::Detail::EnsureTex(gpu, slot.tex, cw, ch, fmtRGBA32, true, false, true, false))
			{
				slot.valid = false;
				slot.hasFbError = false;
				++stats_.uploadFailures;
				out.reason = "upload-failed";
				return out;
			}
			// Record creating device immediately after EnsureTex succeeds so a subsequent UploadFloats failure
			// never leaves slot.tex owned by gpu with ownerGpu_ == nullptr.
			ownerGpu_ = gpu;
			if (!Gpu::Detail::UploadFloats(gpu, slot.tex, slot.rgbaScratch.data()))
			{
				slot.valid = false;
				slot.hasFbError = false;
				++stats_.uploadFailures;
				out.reason = "upload-failed";
				return out;
			}

			slot.key = key;
			slot.valid = true;
			slot.hasFbError = hasFb;
			slot.cellsW = cw;
			slot.cellsH = ch;

			out.tex = slot.tex;
			out.ok = true;
			out.cacheHit = false;
			out.hasFbError = hasFb;
			out.cellsW = cw;
			out.cellsH = ch;
			return out;
		}

		// Uploads a CPU CellMotionField fallback into the shared slot texture, invalidating any cached P2 key first.
		pl_tex UploadCpuFallback(
			pl_gpu gpu,
			pl_fmt fmtRGBA32,
			int slotIndex,
			const CellMotionField* mf,
			const void* vramHost = nullptr)
		{
			if (slotIndex < 0 || slotIndex >= kNumSlots || gpu == nullptr || fmtRGBA32 == nullptr ||
				mf == nullptr || mf->cellsW <= 0 || mf->cellsH <= 0 || !mf->IsWellFormed(mf->cellsW, mf->cellsH))
			{
				return nullptr;
			}

			SyncDevice(gpu);
			ConsumeDirty();
			if (IsVramShed(vramHost))
			{
				Release(gpu);
				++stats_.vramSheds;
				return nullptr;
			}

			// Always invalidate the cached P2 key BEFORE writing CPU fallback pixels into the shared texture.
			Slot& slot = slots_[static_cast<size_t>(slotIndex)];
			slot.valid = false;
			slot.hasFbError = false;

			if (!Gpu::Detail::EnsureTex(gpu, slot.tex, mf->cellsW, mf->cellsH, fmtRGBA32, true, false, true, false))
			{
				++stats_.uploadFailures;
				return nullptr;
			}
			ownerGpu_ = gpu;
			const size_t n = static_cast<size_t>(mf->cellsW) * static_cast<size_t>(mf->cellsH);
			slot.rgbaScratch.assign(n * 4u, 0.0f);
			for (size_t i = 0; i < n; ++i)
			{
				slot.rgbaScratch[i * 4u + 3u] = -1.0f;
				if (mf->valid[i] == 0u || !std::isfinite(mf->vx[i]) || !std::isfinite(mf->vy[i]))
					continue;
				const double conf = (mf->confidence.size() == n && std::isfinite(mf->confidence[i]))
					? (std::max)(0.06, (std::min)(1.0, mf->confidence[i]))
					: 1.0;
				slot.rgbaScratch[i * 4u + 0u] = static_cast<float>(mf->vx[i]);
				slot.rgbaScratch[i * 4u + 1u] = static_cast<float>(mf->vy[i]);
				slot.rgbaScratch[i * 4u + 2u] = static_cast<float>(conf);
			}
			if (!Gpu::Detail::UploadFloats(gpu, slot.tex, slot.rgbaScratch.data()))
			{
				++stats_.uploadFailures;
				return nullptr;
			}
			slot.cellsW = mf->cellsW;
			slot.cellsH = mf->cellsH;
			++stats_.cpuFallbackUploads;
			return slot.tex;
		}

	private:
		struct Slot
		{
			pl_tex tex = nullptr;
			SlotKey key{};
			bool valid = false;
			bool hasFbError = false;
			int cellsW = 0;
			int cellsH = 0;
			std::vector<float> rgbaScratch;
		};

		void SyncDevice(pl_gpu gpu) noexcept
		{
			if (ownerGpu_ != nullptr && ownerGpu_ != gpu)
			{
				// Never call pl_tex_destroy on a different/stale pl_gpu; drop handles and bump generation.
				Release(nullptr);
			}
		}

		void ConsumeDirty() noexcept
		{
			if (dirty_.exchange(false, std::memory_order_acq_rel))
				Invalidate();
		}

		pl_gpu ownerGpu_ = nullptr;
		uint64_t deviceGeneration_ = 1u;
		std::atomic<bool> dirty_{ false };
		std::array<Slot, kNumSlots> slots_{};
		Stats stats_{};
	};
}
