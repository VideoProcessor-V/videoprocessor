// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Wave B (T-A4): Thin host connection bridging renderer settings, per-frame
// entrance offers, discontinuity history resets, status text, and fallback
// sync into the owning GrainLevelModule (inside src/VP-V/modules/repair/grain_split).
// Zero VRAM / zero GPU dispatches when grain_separation == Off or on Original.

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>

#include <DebugLog.h>
#include <libplacebo/renderer.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace Vpv
{
	namespace GrainSeparationHost
	{
		class Connection
		{
		public:
			using SyncFallbackFn = std::function<void(const FallbackCatalog::Decision&)>;

			bool Active() const noexcept
			{
				return mode_ != GrainLevel::GrainSeparationMode::Off;
			}

			std::string StatusShown() const
			{
				std::lock_guard<std::mutex> guard(statusMutex_);
				return status_;
			}

			void OnSettingsApplied(
				const void* host,
				const VpvRenderer::Fields& settings,
				bool originalPathway,
				int queueAhead,
				bool lowLatency,
				const SyncFallbackFn& syncFallback)
			{
				GrainSplit::LevelGpu::TemporalRuntimeConfig cfg;
				cfg.mode = originalPathway
					? GrainLevel::GrainSeparationMode::Off
					: settings.grainSeparation;
				mode_ = cfg.mode;
				const int sharePct = (std::max)(1, (std::min)(50, settings.grainSeparationStepdownShare));
				cfg.stepdownShare = static_cast<double>(sharePct) / 100.0;
				cfg.params.repeatGate = settings.grainSepRepeatGate;
				cfg.queueAhead = queueAhead;
				cfg.lowLatency = lowLatency;
				if (GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule())
				{
					gm->SetTemporalConfigForHost(host, cfg);
					if (cfg.mode == GrainLevel::GrainSeparationMode::Off)
						gm->ForgetTemporalHistory(host);
				}
				if (cfg.mode == GrainLevel::GrainSeparationMode::Off)
					ReleaseFallbacks(syncFallback);
			}

			void OfferFrame(
				const void* host,
				const pl_frame& renderImage,
				uint64_t sourceSequence,
				double sourceRateHz,
				double nowMs,
				int queueAhead,
				bool lowLatency,
				bool discontinuity,
				bool confirmedCut,
				int motionEpoch,
				bool motionEngineOn,
				bool pairTrusted,
				pl_tex flowTex)
			{
				if (mode_ == GrainLevel::GrainSeparationMode::Off)
					return;
				GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule();
				if (!gm)
					return;
				GrainSplit::LevelGpu::TemporalFrameOffer offer;
				offer.nowMs = nowMs;
				offer.sourceHz = sourceRateHz > 0.0 ? sourceRateHz : 0.0;
				offer.sourcePeriodMs = sourceRateHz > 0.0 ? (1000.0 / sourceRateHz) : 0.0;
				offer.queueAhead = queueAhead;
				offer.lowLatency = lowLatency;
				if (discontinuity)
					offer.reset = GrainLevel::Reset::Discontinuity;
				else if (confirmedCut)
					offer.reset = GrainLevel::Reset::HardCut;
				else
					offer.reset = GrainLevel::Reset::None;
				offer.curEpoch = motionEpoch;
				offer.engineOn = motionEngineOn;
				offer.pairTrusted = pairTrusted;
				if (flowTex != nullptr)
				{
					offer.prevFlow.flowTex = flowTex;
					const pl_tex srcTex = (renderImage.num_planes > 0) ? renderImage.planes[0].texture : nullptr;
					const int srcW = srcTex ? srcTex->params.w : 0;
					const int flowW = flowTex->params.w;
					offer.prevFlow.flowStepPx = (srcW > 0 && flowW > 0)
						? (std::max)(1, (srcW + flowW / 2) / flowW)
						: 16;
					offer.prevFlow.bilinear = true;
				}
				gm->OfferTemporalFrame(host, sourceSequence, offer);
			}

			void ForgetHistory(const void* host) const
			{
				if (mode_ == GrainLevel::GrainSeparationMode::Off)
					return;
				if (GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule())
					gm->ForgetTemporalHistory(host);
			}

			void SyncStatusAndFallbacks(const void* host, const SyncFallbackFn& syncFallback)
			{
				if (mode_ == GrainLevel::GrainSeparationMode::Off)
				{
					ReleaseFallbacks(syncFallback);
					return;
				}
				GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule();
				if (!gm)
					return;
				std::string notice;
				if (gm->TakeFillOffNotice(&notice, host) && !notice.empty())
				{
					DebugLog::Log("Grain separation notice: %s", notice.c_str());
					std::lock_guard<std::mutex> guard(statusMutex_);
					lastNotice_ = notice;
				}
				if (syncFallback)
				{
					syncFallback(gm->StepdownDecision(host));
					syncFallback(gm->QueueClampDecision(host));
					syncFallback(gm->RepeatGateOffDecision(host));
					const std::string err = gm->LastTemporalError(host);
					if (!err.empty())
						syncFallback(FallbackCatalog::Engaged(GrainSplit::LevelGpu::kTemporalErrorId, err));
					else
						syncFallback(FallbackCatalog::Released(GrainSplit::LevelGpu::kTemporalErrorId));
				}
				std::string line = gm->TierStatusLine(host);
				const std::string repeatLine = gm->RepeatStatusLine(host);
				if (!repeatLine.empty())
				{
					if (!line.empty()) line += "; ";
					line += repeatLine;
				}
				std::lock_guard<std::mutex> guard(statusMutex_);
				status_ = std::move(line);
			}

			void Release(const void* host, const SyncFallbackFn& syncFallback)
			{
				mode_ = GrainLevel::GrainSeparationMode::Off;
				if (GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule())
					gm->ForgetTemporalHistory(host);
				ReleaseFallbacks(syncFallback);
			}

		private:
			void ReleaseFallbacks(const SyncFallbackFn& syncFallback)
			{
				if (syncFallback)
				{
					syncFallback(FallbackCatalog::Released(GrainLevel::kStepdownFallbackId));
					syncFallback(FallbackCatalog::Released(GrainLevel::kQueueClampFallbackId));
					syncFallback(FallbackCatalog::Released(GrainLevel::kRepeatGateOffFallbackId));
					syncFallback(FallbackCatalog::Released(GrainSplit::LevelGpu::kTemporalErrorId));
				}
				std::lock_guard<std::mutex> guard(statusMutex_);
				status_.clear();
				lastNotice_.clear();
			}

			GrainLevel::GrainSeparationMode mode_ = GrainLevel::GrainSeparationMode::Off;
			mutable std::mutex statusMutex_;
			std::string status_;
			std::string lastNotice_;
		};
	}
}
