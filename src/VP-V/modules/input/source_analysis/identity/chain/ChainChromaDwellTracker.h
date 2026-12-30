// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Pure C++14 header-only whole-picture multi-frame dwell tracker for CR-3a/CR-3b.
// Wraps SourceIdentity::Chain::ChainChromaEstimator outputs on ChainEstimator's
// dwell worker thread (never per-frame on the render thread).
//
// Governing decisions (2026-12-26 RELEASE):
// - CR-B is "undo the player + enlarge once with STEADY".
// - CR-2 stays an empty, bit-exact pass-through. ZERO LAW-0 / LAW-1b / LAW-2 code.
// - Siting policy (2026-12-26 RELEASE, old CR-3 switching withdrawn):
//     Use stated siting; if none stated, Left (SDR) / TopLeft (BT.2020 PQ).
//     Luma-inferred siting was wrong in 10/37 cases: it may ONLY warn, NEVER switch.
// - Native is the default answer: true 4:2:2 / 4:4:4 / RGB stay strictly untouched.
// - First mode is logOnly = true by default; Original pathway forces Off.

#include <VP-V/modules/input/source_analysis/identity/SourceGeometryProduct.h>
#include "ChainChromaEstimator.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace SourceIdentity
{
	namespace Chain
	{
		struct ChromaDwellConfig
		{
			// Existing contract constants cited verbatim from ChainChromaEstimator.h:
			// - dipConfirmThreshold = -0.20 (PROVISIONAL pending Stage S5 G-gate)
			// - lineGateFactor      = 1.5   (matches ChainEvidence.h lineGateFactor)
			// - kernelMarginMin     = 0.05  (matches ChainReading.h:48 ReadingSettings::kernelMarginScale)
			// - sitingMarginMin     = 0.03  (matches ChainEvidence.h:92 |EvidenceSettings::majorityDip|)
			double dipConfirmThreshold = -0.20;
			double lineGateFactor      = 1.5;
			double kernelMarginMin     = 0.05;
			double sitingMarginMin     = 0.03;

			// Dimensionless dwell-observation counts (strict majority against 1-2 frame transients):
			uint16_t confirmDwellObservations = 3;
			uint16_t releaseDwellObservations = 6;
			uint16_t sitingMinVotes = 3;

			// 2026-12-26 RELEASE: log-only by default until Claude approves figures.
			bool logOnlyDefault = true;
		};

		struct ChromaDwellObservation
		{
			bool valid = false;

			// Fact (from capture / ingress metadata — never overwritten by estimator):
			SourceGeometry::ChromaSubsampling deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv420;
			uint8_t deliveredBitDepth = 10;
			bool deliveredFullRange = false;
			bool isDolbyVisionTunnel = false;
			bool isBt2020Pq = false;
			SourceGeometry::ChromaSitingKind statedSiting = SourceGeometry::ChromaSitingKind::Unknown;
                        // Optional geometry/color metadata for source-change resets (0 = unspecified).
                        int width = 0;
                        int height = 0;
                        uint32_t colorSpaceId = 0;

			// Raw whole-picture estimator outputs (from ChainChromaEstimator):
			bool upsampledCandidate = false;
			double dipScore = 0.0;          // <= dipConfirmThreshold (-0.20) to confirm
			double lineGateRatio = 0.0;     // >= lineGateFactor (1.5)
			double kernelMargin = 0.0;      // >= kernelMarginMin (0.05)
			double sitingMargin = 0.0;      // >= sitingMarginMin (0.03)
			double confidence = 0.0;        // [0, 1]
			double sitingConfidence = 0.0;  // [0, 1]

			ChromaOrigin origin = ChromaOrigin::Unknown;
			ChromaUpsamplerFamily upsamplerFamily = ChromaUpsamplerFamily::Unknown;
			ChromaGridSiting siting = ChromaGridSiting::Unknown; // WARN ONLY — never switches!
			uint32_t estimatorReasonBits = 0;
		};

		class ChainChromaDwellTracker
		{
		public:
			explicit ChainChromaDwellTracker(const ChromaDwellConfig& cfg = ChromaDwellConfig())
				: cfg_(cfg)
			{
				Reset(SourceGeometry::kChromaReasonNone);
			}

			void Reset(uint32_t resetReasonBit = SourceGeometry::kChromaReasonDiscontinuityReset)
			{
				state_ = SourceGeometry::ChromaChainRecord();
				state_.gridState = SourceGeometry::ChromaGridState::Native;
				state_.statedSiting = SourceGeometry::ChromaSitingKind::Unknown;
				state_.estimatedSiting = SourceGeometry::ChromaSitingKind::Unknown;
				state_.effectiveSitingForUndo = SourceGeometry::ChromaSitingKind::Left;
				state_.logOnly = cfg_.logOnlyDefault;
				state_.reasonBits = resetReasonBit;

				confirmStreak_ = 0;
				releaseStreak_ = 0;
				totalDwellFrames_ = 0;
				votesLeft_ = 0;
				votesCenter_ = 0;
				votesTopLeft_ = 0;
				lastFilter_ = SourceGeometry::PlayerChromaFilter::Unknown;
				lastOrigin_ = SourceGeometry::ChromaSubsampling::Yuv420;
                                lastWidth_ = 0;
                                lastHeight_ = 0;
                                lastColorSpaceId_ = 0;
				hasDeliveredFact_ = false;
			}

			static SourceGeometry::PlayerChromaFilter MapUpsamplerFamily(
				ChromaUpsamplerFamily family,
				bool* outUnsupported)
			{
				if (outUnsupported != nullptr)
					*outUnsupported = false;
				switch (family)
				{
				case ChromaUpsamplerFamily::PointNearest:
					return SourceGeometry::PlayerChromaFilter::NearestRepeat;
				case ChromaUpsamplerFamily::Bilinear:
					return SourceGeometry::PlayerChromaFilter::Bilinear;
				case ChromaUpsamplerFamily::Lanczos:
					return SourceGeometry::PlayerChromaFilter::Lanczos;
				case ChromaUpsamplerFamily::Bicubic:
				case ChromaUpsamplerFamily::Spline:
				case ChromaUpsamplerFamily::MpegLinear:
					// Explicit abstain rather than guessing Catmull-Rom vs Mitchell vs proprietary cubic.
					if (outUnsupported != nullptr)
						*outUnsupported = true;
					return SourceGeometry::PlayerChromaFilter::Unknown;
				case ChromaUpsamplerFamily::Unknown:
				default:
					return SourceGeometry::PlayerChromaFilter::Unknown;
				}
			}

			static SourceGeometry::ChromaSitingKind MapSiting(ChromaGridSiting s)
			{
				switch (s)
				{
				case ChromaGridSiting::Left:    return SourceGeometry::ChromaSitingKind::Left;
				case ChromaGridSiting::Center:  return SourceGeometry::ChromaSitingKind::Center;
				case ChromaGridSiting::TopLeft: return SourceGeometry::ChromaSitingKind::TopLeft;
				case ChromaGridSiting::Unknown:
				default:                        return SourceGeometry::ChromaSitingKind::Unknown;
				}
			}

			static SourceGeometry::ChromaSubsampling MapOrigin(
				ChromaOrigin origin,
				SourceGeometry::ChromaSubsampling deliveredFallback)
			{
				switch (origin)
				{
				case ChromaOrigin::Subsampled420: return SourceGeometry::ChromaSubsampling::Yuv420;
				case ChromaOrigin::Subsampled422: return SourceGeometry::ChromaSubsampling::Yuv422;
				case ChromaOrigin::Native444:     return SourceGeometry::ChromaSubsampling::Yuv444;
				case ChromaOrigin::Unknown:
				default:                          return deliveredFallback;
				}
			}

			const SourceGeometry::ChromaChainRecord& Update(
				const ChromaDwellObservation& obs,
				bool modeEnabled,
				bool originalPathway)
			{
				uint32_t reasons = SourceGeometry::kChromaReasonNone;
				if (cfg_.logOnlyDefault)
					reasons |= SourceGeometry::kChromaReasonLogOnlyMode;

                                const bool geomChanged =
                                        (lastWidth_ > 0 && obs.width > 0 && obs.width != lastWidth_) ||
                                        (lastHeight_ > 0 && obs.height > 0 && obs.height != lastHeight_) ||
                                        (lastColorSpaceId_ != 0 && obs.colorSpaceId != 0 && obs.colorSpaceId != lastColorSpaceId_);
				const bool sourceChanged =
					hasDeliveredFact_ &&
					(obs.deliveredSubsampling != state_.deliveredSubsampling ||
					 obs.deliveredBitDepth != state_.deliveredBitDepth ||
					 obs.deliveredFullRange != state_.deliveredFullRange ||
					 obs.isDolbyVisionTunnel != state_.isDolbyVisionTunnel ||
					 obs.isBt2020Pq != state_.isBt2020Pq ||
                                         obs.statedSiting != state_.statedSiting ||
                                         geomChanged);
				if (sourceChanged)
				{
					Reset(SourceGeometry::kChromaReasonDiscontinuityReset);
					reasons |= SourceGeometry::kChromaReasonDiscontinuityReset;
				}

				// Capture fact fields — never overwritten by estimator guesses.
				state_.deliveredSubsampling = obs.deliveredSubsampling;
				state_.deliveredBitDepth = obs.deliveredBitDepth;
				state_.deliveredFullRange = obs.deliveredFullRange;
				state_.isDolbyVisionTunnel = obs.isDolbyVisionTunnel;
				state_.isBt2020Pq = obs.isBt2020Pq;
				state_.statedSiting = obs.statedSiting;
				state_.logOnly = cfg_.logOnlyDefault;
                                if (obs.width > 0) lastWidth_ = obs.width;
                                if (obs.height > 0) lastHeight_ = obs.height;
                                if (obs.colorSpaceId != 0) lastColorSpaceId_ = obs.colorSpaceId;
				hasDeliveredFact_ = true;

				if (obs.deliveredBitDepth == 8)
					reasons |= SourceGeometry::kChromaReasonEightBitUndoCaution;

				// 2026-12-26 RELEASE siting rule: stated siting wins; else Left (SDR) / TopLeft (BT.2020 PQ).
				const SourceGeometry::ChromaSitingKind authoritativeSiting =
					SourceGeometry::ResolveChromaSiting(obs.statedSiting, obs.isBt2020Pq);
				state_.effectiveSitingForUndo = authoritativeSiting;
				if (obs.statedSiting == SourceGeometry::ChromaSitingKind::Unknown)
				{
					reasons |= obs.isBt2020Pq
						? SourceGeometry::kChromaReasonDefaultSitingTopLeftPq
						: SourceGeometry::kChromaReasonDefaultSitingLeftSdr;
				}

				// Hard bypass: Original pathway or EstimatorMode::Off.
				if (originalPathway || !modeEnabled)
				{
					ClearEstimateToNative();
					if (!modeEnabled) reasons |= SourceGeometry::kChromaReasonModeOff;
					if (originalPathway) reasons |= SourceGeometry::kChromaReasonOriginalPathwayBypass;
					state_.reasonBits = reasons;
					return state_;
				}

				// Hard bypass: Dolby Vision tunnel.
				if (obs.isDolbyVisionTunnel)
				{
					ClearEstimateToNative();
					state_.reasonBits = reasons | SourceGeometry::kChromaReasonDolbyVisionTunnel;
					return state_;
				}

				// Safety invariant (CR-3b): True 4:2:2, 4:4:4, and RGB stay strictly Native untouched.
				if (obs.deliveredSubsampling == SourceGeometry::ChromaSubsampling::Yuv422)
				{
					ClearEstimateToNative();
					state_.reasonBits = reasons | SourceGeometry::kChromaReasonTrue422Untouched;
					return state_;
				}
				if (obs.deliveredSubsampling == SourceGeometry::ChromaSubsampling::Yuv444)
				{
					ClearEstimateToNative();
					state_.reasonBits = reasons | SourceGeometry::kChromaReasonTrue444Untouched;
					return state_;
				}
				if (obs.deliveredSubsampling == SourceGeometry::ChromaSubsampling::Rgb)
				{
					ClearEstimateToNative();
					state_.reasonBits = reasons | SourceGeometry::kChromaReasonTrueRgbUntouched;
					return state_;
				}

				if (!obs.valid)
				{
					state_.reasonBits = reasons | SourceGeometry::kChromaReasonStaleOrMissingInput;
					return state_;
				}

				++totalDwellFrames_;
                                state_.dwellFrames = (totalDwellFrames_ > 0xFFFFu)
                                        ? static_cast<uint16_t>(0xFFFFu)
                                        : static_cast<uint16_t>(totalDwellFrames_);

				// Whole-picture multi-frame luma-siting voting: WARN ONLY, NEVER switches effectiveSitingForUndo!
				if (obs.sitingMargin >= cfg_.sitingMarginMin)
				{
					const SourceGeometry::ChromaSitingKind s = MapSiting(obs.siting);
					if (s == SourceGeometry::ChromaSitingKind::Left) ++votesLeft_;
					else if (s == SourceGeometry::ChromaSitingKind::Center) ++votesCenter_;
					else if (s == SourceGeometry::ChromaSitingKind::TopLeft) ++votesTopLeft_;
				}
				else
				{
					reasons |= SourceGeometry::kChromaReasonSitingMarginLow;
				}

				SourceGeometry::ChromaSitingKind lumaWinner = SourceGeometry::ChromaSitingKind::Unknown;
                                const uint32_t maxVotes = (std::max)(votesLeft_, (std::max)(votesCenter_, votesTopLeft_));
                                const uint32_t totalVotes = votesLeft_ + votesCenter_ + votesTopLeft_;
				if (maxVotes >= cfg_.sitingMinVotes && totalVotes > 0)
				{
					int ties = 0;
					if (votesLeft_ == maxVotes) { lumaWinner = SourceGeometry::ChromaSitingKind::Left; ++ties; }
					if (votesCenter_ == maxVotes) { lumaWinner = SourceGeometry::ChromaSitingKind::Center; ++ties; }
					if (votesTopLeft_ == maxVotes) { lumaWinner = SourceGeometry::ChromaSitingKind::TopLeft; ++ties; }
					if (ties > 1)
						lumaWinner = SourceGeometry::ChromaSitingKind::Unknown;
				}

				state_.estimatedSiting = lumaWinner;
				state_.sitingConfidence = (totalVotes > 0) ? (static_cast<float>(maxVotes) / static_cast<float>(totalVotes)) : 0.0f;
				// Luma inference may ONLY warn; effectiveSitingForUndo remains authoritativeSiting.
				if (lumaWinner != SourceGeometry::ChromaSitingKind::Unknown && lumaWinner != authoritativeSiting)
					reasons |= SourceGeometry::kChromaReasonLumaSitingMismatchWarn;

				// Upsampler family check.
				bool unsupported = false;
				const SourceGeometry::PlayerChromaFilter mappedFilter =
					MapUpsamplerFamily(obs.upsamplerFamily, &unsupported);
				if (unsupported)
					reasons |= SourceGeometry::kChromaReasonFilterUnsupported;

				const bool passesLine = obs.lineGateRatio >= cfg_.lineGateFactor;
				const bool passesDip = obs.dipScore <= cfg_.dipConfirmThreshold;
				const bool passesKernel = obs.kernelMargin >= cfg_.kernelMarginMin;
				if (!passesLine) reasons |= SourceGeometry::kChromaReasonLineGateFailed;
				if (!passesDip) reasons |= SourceGeometry::kChromaReasonDipBelowConfirm;
				if (!passesKernel) reasons |= SourceGeometry::kChromaReasonKernelMarginLow;

				const bool strongConfirm =
					obs.upsampledCandidate && passesLine && passesDip && passesKernel &&
					mappedFilter != SourceGeometry::PlayerChromaFilter::Unknown;

				if (strongConfirm)
				{
					++confirmStreak_;
					releaseStreak_ = 0;
					lastFilter_ = mappedFilter;
					lastOrigin_ = MapOrigin(obs.origin, obs.deliveredSubsampling);
					if (confirmStreak_ >= cfg_.confirmDwellObservations)
					{
						state_.gridState = SourceGeometry::ChromaGridState::PlayerEnlarged;
						state_.estimatedCodedSubsampling = lastOrigin_;
						state_.estimatedPlayerFilter = lastFilter_;
						state_.confidence = static_cast<float>((std::max)(0.0, (std::min)(1.0, obs.confidence)));
					}
					else
					{
						state_.gridState = SourceGeometry::ChromaGridState::Native;
						reasons |= SourceGeometry::kChromaReasonInsufficientDwell;
					}
				}
				else
				{
					confirmStreak_ = 0;
					if (state_.gridState == SourceGeometry::ChromaGridState::PlayerEnlarged)
					{
						++releaseStreak_;
						if (releaseStreak_ >= cfg_.releaseDwellObservations)
						{
							state_.gridState = SourceGeometry::ChromaGridState::Native;
							state_.estimatedCodedSubsampling = obs.deliveredSubsampling;
							state_.estimatedPlayerFilter = SourceGeometry::PlayerChromaFilter::Unknown;
							state_.confidence = 0.0f;
							releaseStreak_ = 0;
						}
						else
						{
							reasons |= SourceGeometry::kChromaReasonHysteresisHold;
						}
					}
					else if (unsupported)
					{
						state_.gridState = SourceGeometry::ChromaGridState::Unknown;
						state_.estimatedPlayerFilter = SourceGeometry::PlayerChromaFilter::Unknown;
					}
					else
					{
						state_.gridState = SourceGeometry::ChromaGridState::Native;
						state_.estimatedCodedSubsampling = obs.deliveredSubsampling;
						state_.estimatedPlayerFilter = SourceGeometry::PlayerChromaFilter::Unknown;
						state_.confidence = 0.0f;
					}
				}

				state_.reasonBits = reasons | obs.estimatorReasonBits;
				return state_;
			}

			const SourceGeometry::ChromaChainRecord& Current() const { return state_; }

		private:
			void ClearEstimateToNative()
			{
				confirmStreak_ = 0;
				releaseStreak_ = 0;
                                totalDwellFrames_ = 0;
                                votesLeft_ = 0;
                                votesCenter_ = 0;
                                votesTopLeft_ = 0;
				state_.gridState = SourceGeometry::ChromaGridState::Native;
				state_.estimatedCodedSubsampling = state_.deliveredSubsampling;
				state_.estimatedPlayerFilter = SourceGeometry::PlayerChromaFilter::Unknown;
				state_.estimatedSiting = SourceGeometry::ChromaSitingKind::Unknown;
				state_.effectiveSitingForUndo = SourceGeometry::ResolveChromaSiting(state_.statedSiting, state_.isBt2020Pq);
				state_.confidence = 0.0f;
				state_.sitingConfidence = 0.0f;
                                state_.dwellFrames = 0;
			}

			ChromaDwellConfig cfg_;
			SourceGeometry::ChromaChainRecord state_;
			uint16_t confirmStreak_ = 0;
			uint16_t releaseStreak_ = 0;
                        uint32_t totalDwellFrames_ = 0;
                        uint32_t votesLeft_ = 0;
                        uint32_t votesCenter_ = 0;
                        uint32_t votesTopLeft_ = 0;
			SourceGeometry::PlayerChromaFilter lastFilter_ = SourceGeometry::PlayerChromaFilter::Unknown;
			SourceGeometry::ChromaSubsampling lastOrigin_ = SourceGeometry::ChromaSubsampling::Yuv420;
                        int lastWidth_ = 0;
                        int lastHeight_ = 0;
                        uint32_t lastColorSpaceId_ = 0;
			bool hasDeliveredFact_ = false;
		};
	} // namespace Chain
} // namespace SourceIdentity
