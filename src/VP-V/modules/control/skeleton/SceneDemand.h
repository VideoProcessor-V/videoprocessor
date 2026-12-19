// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// U7 demand-driven (owner 2026-12-05 10:18 "U7 demand-driven"): a consumer of the scene product (U7: cuts, fades) raises the
// host's frame-analysis store while it runs, so on the default configuration (frame_analysis_store off, analysis_lane off)
// it reads U7's answer instead of taking its private stand-in. The configuration is never changed; the raise is withdrawn
// when the consumer stops, on the Original pathway and at teardown. Pattern: the P6-CUTLAW scene seam (LvrHostAccess.inl
// EnsureSceneSeamDemand): one entry per (host, owner) in the skeleton's external demand, re-declared after an erasure,
// moved cleanly when the host changes.
//
//   SceneDemand d;                                    // one per consumer, member of the consumer
//   d.Ensure(host, this, kSceneDemandHdrVeto, "input.hdr_veto (scene cuts)", "HDR veto");   // every frame; idempotent
//   d.Clear(this);                                    // consumer stopped / Original / teardown
//
// `reason` appears on Ctrl+I as "frame-analysis store on (demand: <reason>[, <reason>])" (reasons of one host are deduplicated and
// comma-joined by the skeleton). Any thread (its own mutex). Never in the Original pathway: the caller clears there.

#include <VP-V/core/Products.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace Vpv
{
	namespace Skeleton
	{
		// Consumer ids of the U7 demand declarations. Unique among the consumer ids the skeleton sees (0x0300.. catalog consumers,
		// 0x0600 LED, 0x444E dither, 0x5343 scene seam).
		constexpr uint16_t kSceneDemandSourceResolution = 0x5352u;   // "SR": the source-resolution monitor's latch (SRM)
		constexpr uint16_t kSceneDemandMotionCutVeto = 0x4D56u;      // "MV": the matcher's U7 read and MotionValidity's cut veto
		constexpr uint16_t kSceneDemandHdrVeto = 0x4856u;            // "HV": the HDR inference's SDR veto

		// The reason strings (exact; they show on Ctrl+I).
		constexpr const char* kSceneDemandReasonSourceResolution = "source-resolution latch";
		constexpr const char* kSceneDemandReasonMotionCutVeto = "motion cut veto";
		constexpr const char* kSceneDemandReasonHdrVeto = "HDR veto";

		class SceneDemand
		{
		public:
			SceneDemand() = default;
			SceneDemand(const SceneDemand&) = delete;
			SceneDemand& operator=(const SceneDemand&) = delete;

			// Holds the raise for (host, owner). Idempotent while nothing changed; re-declares after the skeleton erased the entry
			// (GpuReleased / Shutdown); moves cleanly when the host differs from the one held. True = the raise is held.
			// False = nothing is held (no host, or no skeleton module): the consumer takes its visible stand-in.
			bool Ensure(const void* host, const void* owner, uint16_t consumerId, const char* name, const char* reason)
			{
				std::lock_guard<std::mutex> lock(mutex_);
				IExternalDemand* demand = host != nullptr ? Demand() : nullptr;
				if (demand == nullptr)
				{
					active_ = false;
					host_ = nullptr;
					erasures_ = 0;
					return false;
				}
				const uint64_t erasures = demand->ExternalErasures(host);
				if (active_ && host_ == host && erasures_ == erasures)
					return true;
				if (active_ && host_ != nullptr && host_ != host)
					demand->ClearExternalDemand(host_, owner);
				VpSkeleton::ConsumerDecl c;
				c.id = consumerId;
				c.name = name;
				VpSkeleton::AddConsume(c, VpSkeleton::kP4SourceStats, 0);
				VpSkeleton::AddConsume(c, VpSkeleton::kP4SourceStats, 1);
				const uint64_t before = demand->ExternalErasures(host);
				demand->SetRaisingExternalDemand(host, owner, std::vector<VpSkeleton::ConsumerDecl>(1, c),
					std::vector<VpSkeleton::ProductId>(), std::string(reason != nullptr ? reason : ""));
				active_ = true;
				host_ = host;
				erasures_ = before;
				return true;
			}

			// Withdraws the raise. Safe when nothing is held.
			void Clear(const void* owner)
			{
				std::lock_guard<std::mutex> lock(mutex_);
				if (!active_)
					return;
				if (IExternalDemand* demand = Demand())
					if (host_ != nullptr)
						demand->ClearExternalDemand(host_, owner);
				active_ = false;
				host_ = nullptr;
				erasures_ = 0;
			}

			bool Active() const
			{
				std::lock_guard<std::mutex> lock(mutex_);
				return active_;
			}

			const void* Host() const
			{
				std::lock_guard<std::mutex> lock(mutex_);
				return host_;
			}

		private:
			mutable std::mutex mutex_;
			bool active_ = false;
			const void* host_ = nullptr;
			uint64_t erasures_ = 0;
		};
	}
}
