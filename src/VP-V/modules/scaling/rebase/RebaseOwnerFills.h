// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// W6-3d / P-10 (PRODUCER-NP-P6): Skeleton owner fills for kP0RebaseDecision (CPU, 256 B POD)
// and kP6EntranceAhead (GPU, 0-byte view backed in-place by EntranceSegment's entranceRing).
//
// Zero libplacebo headers and zero inline function bodies here (keeps Bill TU +0 and satisfies
// PrivateTextureScanTests::OwnerFillsTakeNoPrivateGpu). All bodies live in RebaseOwnerFills.cpp.

#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/scaling/rebase/RebaseDecision.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct pl_frame;   // libplacebo's frame descriptor (D1 publishes from it; no libplacebo header here)

namespace Vpv
{
	namespace Skeleton
	{
		struct IExternalDemand;
	}
	namespace Capture
	{
		struct SourcePlaneSet;
	}
}

namespace VpRebase
{
	namespace OwnerFills
	{
		constexpr const char* kUnit = "scaling/rebase";
		constexpr uint32_t kDecisionMagic = 0x50305242u;   // 'P0RB'
		constexpr uint32_t kDecisionRecordVersion = 1u;

		// 256-byte POD wire layout of kP0RebaseDecision (Products.h p0.size.fixedBytes == 256).
		struct DecisionRecord
		{
			uint32_t magic = kDecisionMagic;
			uint32_t version = kDecisionRecordVersion;
			uint64_t seq = 0;
			double factorH = 1.0;
			double fromH = 1.0;
			double weightH = 1.0;
			double factorV = 1.0;
			double fromV = 1.0;
			double weightV = 1.0;
			int32_t kernel = -1;
			uint32_t flags = 0;   // bit 0: changedH, bit 1: changedV, bit 2: kernelChanged, bit 3: preview
			float latentQuantStepCodes = 1.0f;
			uint8_t bitDepthOrigin = 0;
			uint8_t padForensics[3] = {};
			uint8_t reserved[176] = {};
		};
		static_assert(sizeof(DecisionRecord) == 256, "kP0RebaseDecision POD size must match Products.h fixedBytes (256)");

		// Opaque request/result passed from kP6EntranceAhead's owner fill into the host's EntranceSegment runner.
		struct EntranceAheadRunRequest
		{
			const void* host = nullptr;  // renderer host pointer (for SourcePlanes::Find reconstruction on standalone Acquire)
			uint64_t seq = 0;            // B's source frame sequence (nextSequence)
			uint64_t aSequence = 0;      // current A sequence (defaults to seq - 1 on standalone Acquire)
			void* lumaTex = nullptr;     // opaque pl_tex from Acquire(kP13SourceRing, seq, Gpu, plane 1)
			void* chromaTex = nullptr;   // opaque pl_tex from Acquire(kP13SourceRing, seq, Gpu, plane 2)
			const void* lumaFacts = nullptr;   // const Vpv::Capture::SourcePlaneSet* from SourcePlanes::FactsOf(rLuma)
			const void* chromaFacts = nullptr; // const Vpv::Capture::SourcePlaneSet* from SourcePlanes::FactsOf(rChroma)
			Decision decision;           // from Acquire(kP0RebaseDecision, seq, Cpu)
			// H-02: deferred optional P3 acquisition invoked ONLY by stateful entrance stages AFTER FieldAhead succeeds.
			std::function<void*(uint64_t)> acquireP3;
		};

		struct EntranceAheadRunResult
		{
			void* outLumaTex = nullptr;          // opaque pl_tex in entranceRing (or rawB luma if identity)
			void* outChromaTex = nullptr;        // opaque pl_tex in entranceRing (or rawB chroma if identity)
			const void* ownedEntrance = nullptr; // const EntranceSegment::OwnedEntrance* in entranceRing
			uint32_t width = 0;
			uint32_t height = 0;
			bool identity = false;
			uint64_t ringGen = 0;                // M-02: Segment entranceRing generation at fill time
			std::shared_ptr<const std::atomic<uint64_t>> liveRingGen;  // M-02: live generation counter for stale-view detection
			std::string declineReason;
		};

		using EntranceAheadRunner = std::function<bool(const EntranceAheadRunRequest&, EntranceAheadRunResult&)>;
		using EntranceSourceCheck = std::function<bool(uint64_t seq, std::string& declineReason)>;

		// Pure serialization & non-mutating look-ahead preview helpers for kP0RebaseDecision.
		void SerialiseDecision(const Decision& d, bool isPreview, std::vector<uint8_t>& out);
		bool DeserialiseDecision(const uint8_t* data, size_t size, Decision& out, bool* isPreview = nullptr);
		bool DecisionOf(const VpSkeleton::AcquireResult& r, Decision& out, bool* isPreview = nullptr);
		Decision PreviewDecision(const Decision& current, uint64_t targetSeq, double fadeUsH, double fadeUsV, double periodUs);

		// Per-host decision & runner publication (render thread writes; Acquire reads cleanly under leaf mutex).
		void PublishDecision(const void* host, const Decision& d, double fadeUsH = 0.0, double fadeUsV = 0.0, double periodUs = 0.0);
		bool HasDecision(const void* host);
		void ClearDecision(const void* host);

		void SetEntranceRunner(const void* host, EntranceAheadRunner runner, EntranceSourceCheck eligible = EntranceSourceCheck());
		void ClearEntranceRunner(const void* host);
		void SetEntranceAheadActive(const void* host, bool active);
		bool IsEntranceAheadActive(const void* host);
		void ClearHost(const void* host);

		// Extract the EntranceSegment::OwnedEntrance* or full EntranceAheadRunResult from a kP6EntranceAhead AcquireResult.
		const void* OwnedEntranceOf(const VpSkeleton::AcquireResult& r);
		bool EntranceResultOf(const VpSkeleton::AcquireResult& r, EntranceAheadRunResult& out);

		// Skeleton owner fills (owner = "scaling/rebase").
		VpSkeleton::OwnerFill MakeP0OwnerFill();
		VpSkeleton::OwnerFill MakeP6OwnerFill();

		// CF-D D1 (kRebasedPlanes, id 38, GPU form, 0 bytes): the planes of the frame AFTER scaling.rebase, published by the re-base stage from
		// the textures it already made (no compute). Key: VariantKey{stage = RebasedStage(), plane = the P13 plane number (1 = first plane, 2,
		// 3), width x height of that plane or none}. A frame the stage did not re-base this render frame is absent: the fill declines with that
		// cause, so every reader's visible reason names it. Render thread; offers are frame-scoped (Begin drops them) and keyed by sequence.
		uint8_t RebasedStage();   // VariantKey::StageAfter(scaling.rebase)
		VpSkeleton::VariantKey RebasedPlaneKey(int plane1Based, uint32_t width = 0, uint32_t height = 0);
		// `slot` = the SourceRebase slot the planes live in (0 main, 1 A / extra, 2 crossfade); `generation` = the entrance generation.
		// NoteRebaseApply is called for EVERY re-base Apply into a slot (it overwrites or recreates the slot's textures) and stales the
		// published sets of that slot: the owner fill declines them ("rebased planes: the slot was re-used by a later entrance run") and
		// RebasedStampCurrent verifies slot, run, generation, and each plane's texture pointer and dimensions (returning false on any drift).
		// NoteRebaseRelease / NoteTexturesReleased clear live sets and bump slot run numbers on GPU release so no stale stamp survives.
		void NoteRebaseApply(const void* host, int slot);
		void NoteRebaseRelease(const void* host);
		void NoteTexturesReleased(const void* const* textures, size_t count);
		void PublishRebasedPlanes(const void* host, uint64_t seq, const pl_frame& rebased, int slot, uint64_t generation);
		bool HasPublishedRebasedPlane(uint64_t seq, int planeIndex, const void* tex, int texW = 0, int texH = 0,
			const void* host = nullptr);
		bool RebasedStampCurrent(const void* host, const Vpv::Capture::SourcePlaneSet* set);
		void ClearRebasedPlanes(const void* host);
		const Vpv::Capture::SourcePlaneSet* RebasedFactsOf(const VpSkeleton::AcquireResult& r);
		VpSkeleton::OwnerFill MakeP38OwnerFill();

		// Hub module registration (called from HubBootstrap.cpp; idempotent) & explicit helper for unit tests.
		void RegisterRebaseOwnerModule();
		bool EnsureRebaseOwnerFillsRegistered(Vpv::Skeleton::IExternalDemand* demand = nullptr);
		// Re-registration of kRebasedPlanes alone (idempotent: AlreadyRegistered counts as registered); tests and the hub module call it.
		bool EnsureRebasedPlanesRegistered(Vpv::Skeleton::IExternalDemand* demand = nullptr);
	}
}
