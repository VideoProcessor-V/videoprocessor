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
#include <VP-V/modules/repair/grain_split/GrainTierPolicy.h>

#include <DebugLog.h>
#include <libplacebo/renderer.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <cmath>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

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
				return mode_.load(std::memory_order_acquire) != GrainLevel::GrainSeparationMode::Off;
			}

			std::string StatusShown() const
			{
				std::lock_guard<std::mutex> guard(statusMutex_);
				return status_;
			}

			static GrainSplit::LevelGpu::TemporalRuntimeConfig BuildTemporalConfig(
				const VpvRenderer::Fields& settings,
				bool originalPathway,
				int queueAhead,
				bool lowLatency)
			{
				GrainSplit::LevelGpu::TemporalRuntimeConfig cfg;
				cfg.mode = originalPathway
					? GrainLevel::GrainSeparationMode::Off
					: settings.grainSeparation;
				const int sharePct = (std::max)(1, (std::min)(50, settings.grainSeparationStepdownShare));
				cfg.stepdownShare = static_cast<double>(sharePct) / 100.0;
				cfg.params.repeatGate = settings.grainSepRepeatGate;
				// Owner-ordered F34 sub-settings: dctShifts (2 | 4), kappa (0.5..3.0), neighbours (auto | 6 | 8 | 12).
				cfg.params.dctShifts = (settings.grainSepDctShifts == 2) ? 2 : 4;
				if (std::isfinite(settings.grainSepKappa) && settings.grainSepKappa >= 0.5 && settings.grainSepKappa <= 3.0)
					cfg.params.neighbourKappa = settings.grainSepKappa;
				if (settings.grainSepNeighbours == "6")
				{
					cfg.params.backFrames = 6;
					cfg.params.aheadFrames = 0;
				}
				else if (settings.grainSepNeighbours == "8")
				{
					cfg.params.backFrames = 6;
					cfg.params.aheadFrames = 2;
				}
				else if (settings.grainSepNeighbours == "12")
				{
					cfg.params.backFrames = 8;
					cfg.params.aheadFrames = 4;
				}
				cfg.queueAhead = queueAhead;
				cfg.lowLatency = lowLatency;
				return cfg;
			}

			GrainSplit::LevelGpu::TemporalFrameOffer BuildFrameOfferBase(
				double sourceRateHz,
				double nowMs,
				int queueAhead,
				bool lowLatency,
				bool discontinuity,
				bool confirmedCut,
				int motionEpoch,
				bool motionEngineOn,
				bool confirmedFade,
				bool wantPixelOutputs,
				double delayBudgetMs = 0.0,
				double displayHz = 0.0,
				double signalHz = 0.0,
				int swapchainFrames = DelayBudget::kSwapchainFrames,
				double uploadMs = 0.0,
				double motionMs = 0.0,
				double fixedCostsMsOverride = -1.0) const
			{
				const bool wasFading = prevConfirmedFade_.exchange(confirmedFade, std::memory_order_acq_rel);
				GrainSplit::LevelGpu::TemporalFrameOffer offer;
				offer.nowMs = nowMs;
				offer.sourceHz = sourceRateHz > 0.0 ? sourceRateHz : 0.0;
				offer.sourcePeriodMs = sourceRateHz > 0.0 ? (1000.0 / sourceRateHz) : 0.0;
				offer.queueAhead = queueAhead;
				offer.lowLatency = lowLatency;
				offer.delayBudgetMs = delayBudgetMs;
				offer.displayHz = displayHz;
				offer.signalHz = signalHz;
				offer.swapchainFrames = swapchainFrames;
				offer.uploadMs = uploadMs;
				offer.motionMs = motionMs;
				offer.fixedCostsMsOverride = fixedCostsMsOverride;
				if (discontinuity)
					offer.reset = GrainLevel::Reset::MotionEpoch;
				else if (confirmedCut)
					offer.reset = GrainLevel::Reset::Cut;
				else if (confirmedFade && !wasFading)
					offer.reset = GrainLevel::Reset::FadeStart;
				else
					offer.reset = GrainLevel::Reset::None;
				offer.fading = confirmedFade;
				offer.wantPixelOutputs = wantPixelOutputs;
				offer.curEpoch = motionEpoch;
				offer.engineOn = motionEngineOn;
				return offer;
			}

			void OnSettingsApplied(
				const void* host,
				const VpvRenderer::Fields& settings,
				bool originalPathway,
				int queueAhead,
				bool lowLatency,
				const SyncFallbackFn& syncFallback,
				pl_gpu gpu = nullptr)
			{
				const GrainSplit::LevelGpu::TemporalRuntimeConfig cfg =
					BuildTemporalConfig(settings, originalPathway, queueAhead, lowLatency);
				mode_.store(cfg.mode, std::memory_order_release);
				if (cfg.mode == GrainLevel::GrainSeparationMode::Off)
					prevConfirmedFade_.store(false, std::memory_order_release);
				if (GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule())
				{
					gm->SetTemporalConfigForHost(host, cfg);
					if (originalPathway || cfg.mode == GrainLevel::GrainSeparationMode::Off)
					{
						gm->ReleaseTemporalOnOriginalSwitch(host, gpu);
						gm->ForgetTemporalHistory(host);
					}
				}
				if (cfg.mode == GrainLevel::GrainSeparationMode::Off)
					ReleaseFallbacks(syncFallback);
			}

			// Note: prevBackwardFlowTex MUST represent pair (t-1, t) with valid trust in .z > 0.0 (never future pair (t, t+1)):
			// either directly backward (t -> t-1) with invertForwardFlow == false, or VerifiedField::fwd (t-1 -> t) with
			// invertForwardFlow == true (inverted on the GPU in FlowSamplerGlsl).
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
				pl_tex prevBackwardFlowTex,
				int flowStepPxOverride = 0,
				float flowVectorScale = 1.0f,
				bool invertForwardFlow = false,
				bool confirmedFade = false,
				bool wantPixelOutputs = false,
				double delayBudgetMs = 0.0,
				double displayHz = 0.0,
				double signalHz = 0.0,
				int swapchainFrames = DelayBudget::kSwapchainFrames,
				double uploadMs = 0.0,
				double motionMs = 0.0,
				double fixedCostsMsOverride = -1.0)
			{
				if (mode_.load(std::memory_order_acquire) == GrainLevel::GrainSeparationMode::Off)
					return;
				GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule();
				if (!gm)
					return;
				GrainSplit::LevelGpu::TemporalFrameOffer offer = BuildFrameOfferBase(
					sourceRateHz, nowMs, queueAhead, lowLatency, discontinuity, confirmedCut,
					motionEpoch, motionEngineOn, confirmedFade, wantPixelOutputs,
					delayBudgetMs, displayHz, signalHz, swapchainFrames, uploadMs, motionMs, fixedCostsMsOverride);
				offer.pairTrusted = (prevBackwardFlowTex != nullptr) && pairTrusted;
				if (prevBackwardFlowTex != nullptr)
				{
					offer.prevFlow.flowTex = prevBackwardFlowTex;
					const pl_tex srcTex = (renderImage.num_planes > 0) ? renderImage.planes[0].texture : nullptr;
					const int srcW = srcTex ? srcTex->params.w : 0;
					const int flowW = prevBackwardFlowTex->params.w;
					offer.prevFlow.flowStepPx = (flowStepPxOverride > 0)
						? flowStepPxOverride
						: ((srcW > 0 && flowW > 0) ? (std::max)(1, (srcW + flowW / 2) / flowW) : 16);
					offer.prevFlow.vectorScale = (std::isfinite(flowVectorScale) && flowVectorScale > 0.0f) ? flowVectorScale : 1.0f;
					offer.prevFlow.bilinear = true;
					offer.prevFlow.invertForward = invertForwardFlow;
				}
				gm->OfferTemporalFrame(host, sourceSequence, offer);
			}

			void OfferFrameWithPlane(
				const void* host,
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
				VpComposed::Plane&& prevBackwardPlane,
				bool confirmedFade = false,
				bool wantPixelOutputs = false,
				double delayBudgetMs = 0.0,
				double displayHz = 0.0,
				double signalHz = 0.0,
				int swapchainFrames = DelayBudget::kSwapchainFrames,
				double uploadMs = 0.0,
				double motionMs = 0.0,
				double fixedCostsMsOverride = -1.0)
			{
				if (mode_.load(std::memory_order_acquire) == GrainLevel::GrainSeparationMode::Off)
					return;
				GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule();
				if (!gm)
					return;
				GrainSplit::LevelGpu::TemporalFrameOffer offer = BuildFrameOfferBase(
					sourceRateHz, nowMs, queueAhead, lowLatency, discontinuity, confirmedCut,
					motionEpoch, motionEngineOn, confirmedFade, wantPixelOutputs,
					delayBudgetMs, displayHz, signalHz, swapchainFrames, uploadMs, motionMs, fixedCostsMsOverride);
				const size_t n = (prevBackwardPlane.w > 0 && prevBackwardPlane.h > 0)
					? static_cast<size_t>(prevBackwardPlane.w) * static_cast<size_t>(prevBackwardPlane.h)
					: 0u;
				const bool validPlane = pairTrusted && n > 0u && prevBackwardPlane.step > 0 &&
					prevBackwardPlane.dx.size() >= n && prevBackwardPlane.dy.size() >= n && prevBackwardPlane.trust.size() >= n;
				offer.pairTrusted = validPlane;
				if (validPlane)
				{
					const int stepPx = prevBackwardPlane.step;
					offer.prevFlow.ownedPlane = std::make_shared<const VpComposed::Plane>(std::move(prevBackwardPlane));
					offer.prevFlow.flowStepPx = stepPx;
					offer.prevFlow.bilinear = true;
				}
				gm->OfferTemporalFrame(host, sourceSequence, offer);
			}

			void ForgetHistory(const void* host) const
			{
				prevConfirmedFade_.store(false, std::memory_order_release);
				if (mode_.load(std::memory_order_acquire) == GrainLevel::GrainSeparationMode::Off)
					return;
				if (GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule())
					gm->ForgetTemporalHistory(host);
			}

			void SyncStatusAndFallbacks(const void* host, const SyncFallbackFn& syncFallback)
			{
				if (mode_.load(std::memory_order_acquire) == GrainLevel::GrainSeparationMode::Off)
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
				mode_.store(GrainLevel::GrainSeparationMode::Off, std::memory_order_release);
				prevConfirmedFade_.store(false, std::memory_order_release);
				if (GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule())
				{
					GrainSplit::LevelGpu::TemporalRuntimeConfig offCfg;
					offCfg.mode = GrainLevel::GrainSeparationMode::Off;
					gm->SetTemporalConfigForHost(host, offCfg);
					gm->ForgetTemporalHistory(host);
				}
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

			std::atomic<GrainLevel::GrainSeparationMode> mode_{ GrainLevel::GrainSeparationMode::Off };
			mutable std::atomic<bool> prevConfirmedFade_{ false };
			mutable std::mutex statusMutex_;
			std::string status_;
			std::string lastNotice_;
		};
	}
}
