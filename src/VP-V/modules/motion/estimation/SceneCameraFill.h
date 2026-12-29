// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// motion/estimation: read-only OWNER FILL of kSceneCamera (id 40, token "scene_camera") for AcquireForm::Cpu
// (CAMERA-BUILD-SPEC-2, Section 6; pattern: P3FieldFill.h).
//
// Spec Section 6 semantics (mandatory contract for all future readers):
// "Moves with camera" is a hint, never "behind"; no mark means nothing. On moving things the block
// vector is the thing's motion, not the wall's. The error is a decision number, not an error map.
//
// Contract:
//   - Owner unit: "motion/estimation" (ProductCatalog.h kSceneCamera row).
//   - Default variant only (variantAxes = 0).
//   - Render thread only (renderThreadOnly = true, matching IVectorEngine::SceneCameraOf).
//   - Frame-scoped (frameScoped = true, Scope::Frame) so late-cut withdrawals and epoch moves take
//     effect immediately and never serve stale cached records.
//   - Read-only: asking NEVER calculates, NEVER starts the matcher or NVOF producer, and NEVER waits
//     on the GPU. Declines are always visible via out.declineReason.
//   - Shared camera motion helpers live in VpSceneCamera (SceneCameraEngine.h / CardCameraRunner.h):
//       w = h6*X + h7*Y + h8; motion = ((h0*X + h1*Y + h2)/w - X, (h3*X + h4*Y + h5)/w - Y)
//       4K source: h2, h5 * 2; h6, h7 / 2 (ScaleHomographyFor4K). Backward: same with hInv.
#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/motion/estimation/P3FieldFill.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>
#include <VP-V/modules/motion/estimation/scene_camera/SceneCameraEngine.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

namespace VpMotion
{
	static constexpr const char* kSceneCameraUnit = "motion/estimation";
	static constexpr size_t kSceneCameraWireBytes = VpSkeleton::kSceneCameraRecordBytes; // 132 bytes

	inline size_t EncodeSceneCameraRecord(const VpSceneCamera::SceneCameraRecord& rec, uint8_t* dst, size_t cap) noexcept
	{
		if (!dst || cap < kSceneCameraWireBytes)
			return 0u;
		size_t off = 0u;
		auto put = [&](const void* src, size_t n) {
			std::memcpy(dst + off, src, n);
			off += n;
		};
		const uint32_t validWord = rec.valid ? 1u : 0u;
		put(&rec.fromFrame, sizeof(rec.fromFrame));
		put(&rec.toFrame, sizeof(rec.toFrame));
		put(&rec.streamEra, sizeof(rec.streamEra));
		put(&validWord, sizeof(validWord));
		put(rec.h, sizeof(rec.h));
		put(rec.hInv, sizeof(rec.hInv));
		put(&rec.solidBlocks, sizeof(rec.solidBlocks));
		put(&rec.measuredBlocks, sizeof(rec.measuredBlocks));
		put(&rec.activeBlocks, sizeof(rec.activeBlocks));
		put(&rec.replacedBlocks, sizeof(rec.replacedBlocks));
		put(&rec.onPlaneBlocks, sizeof(rec.onPlaneBlocks));
		put(&rec.planeShare, sizeof(rec.planeShare));
		put(&rec.pictureSpread, sizeof(rec.pictureSpread));
		put(&rec.shiftPx, sizeof(rec.shiftPx));
		return off == kSceneCameraWireBytes ? off : 0u;
	}

	inline bool DecodeSceneCameraRecord(const uint8_t* src, size_t len, VpSceneCamera::SceneCameraRecord& out) noexcept
	{
		out = VpSceneCamera::SceneCameraRecord{};
		if (!src || len < kSceneCameraWireBytes)
			return false;
		size_t off = 0u;
		auto get = [&](void* dst, size_t n) {
			std::memcpy(dst, src + off, n);
			off += n;
		};
		uint32_t validWord = 0u;
		get(&out.fromFrame, sizeof(out.fromFrame));
		get(&out.toFrame, sizeof(out.toFrame));
		get(&out.streamEra, sizeof(out.streamEra));
		get(&validWord, sizeof(validWord));
		out.valid = (validWord != 0u);
		get(out.h, sizeof(out.h));
		get(out.hInv, sizeof(out.hInv));
		get(&out.solidBlocks, sizeof(out.solidBlocks));
		get(&out.measuredBlocks, sizeof(out.measuredBlocks));
		get(&out.activeBlocks, sizeof(out.activeBlocks));
		get(&out.replacedBlocks, sizeof(out.replacedBlocks));
		get(&out.onPlaneBlocks, sizeof(out.onPlaneBlocks));
		get(&out.planeShare, sizeof(out.planeShare));
		get(&out.pictureSpread, sizeof(out.pictureSpread));
		get(&out.shiftPx, sizeof(out.shiftPx));
		return off == kSceneCameraWireBytes;
	}

	inline VpSkeleton::OwnerFill MakeSceneCameraOwnerFill(P3EngineOf engineOf = P3EngineOf())
	{
		VpSkeleton::OwnerFill f;
		f.variantAxes = 0;
		f.frameScoped = true;
		f.renderThreadOnly = true;
		f.fill = [engineOf](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
			IVectorEngine* engine = engineOf ? engineOf(req.host) : P3DefaultEngineOf(req.host);
			if (engine == nullptr)
			{
				out.declineReason = "scene camera: engine absent";
				return false;
			}
			VpSceneCamera::SceneCameraRecord rec;
			if (!engine->SceneCameraOf(req.seq, rec) || !rec.valid)
			{
				out.declineReason = "scene camera: no valid camera record for seq";
				return false;
			}
			out.bytes.resize(kSceneCameraWireBytes);
			if (EncodeSceneCameraRecord(rec, out.bytes.data(), out.bytes.size()) != kSceneCameraWireBytes)
			{
				out.bytes.clear();
				out.declineReason = "scene camera: record encode failed";
				return false;
			}
			out.scope = VpSkeleton::OwnerFillOutput::Scope::Frame;
			return true;
		};
		return f;
	}

	// Registers the kSceneCamera CPU owner fill with the skeleton found via the hub (or an injected demand in tests).
	inline bool TryRegisterSceneCameraFill(Vpv::Skeleton::IExternalDemand* demand = nullptr, P3EngineOf engineOf = P3EngineOf())
	{
		if (demand == nullptr)
			demand = static_cast<Vpv::Skeleton::IExternalDemand*>(
				Vpv::Hub::ExtensionHub::Instance().Query(Vpv::Skeleton::kExternalDemandQueryId));
		if (demand == nullptr)
			return false;
		const VpSkeleton::SkeletonMemo::Registration r = demand->RegisterOwnerFill(
			VpSkeleton::kSceneCamera, VpSkeleton::AcquireForm::Cpu, kSceneCameraUnit, MakeSceneCameraOwnerFill(std::move(engineOf)));
		return r == VpSkeleton::SkeletonMemo::Registration::Registered
			|| r == VpSkeleton::SkeletonMemo::Registration::AlreadyRegistered;
	}

	// Consumer helper: acquires kSceneCamera (CPU) through SkeletonMemo::Acquire and decodes the SceneCameraRecord.
	inline bool AcquireSceneCamera(
		VpSkeleton::SkeletonMemo& memo,
		uint64_t seq,
		VpSceneCamera::SceneCameraRecord& outRec,
		VpSkeleton::AcquireResult* outResult = nullptr)
	{
		outRec = VpSceneCamera::SceneCameraRecord{};
		VpSkeleton::AcquireResult r = memo.Acquire(VpSkeleton::kSceneCamera, seq, VpSkeleton::AcquireForm::Cpu);
		const bool ok = r.Ok() && r.cpu != nullptr && r.cpuBytes >= kSceneCameraWireBytes
			&& DecodeSceneCameraRecord(r.cpu, r.cpuBytes, outRec) && outRec.valid;
		if (outResult != nullptr)
			*outResult = std::move(r);
		return ok;
	}
} // namespace VpMotion
