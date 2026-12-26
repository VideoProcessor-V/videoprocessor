// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Wave B (T-A4): Thin host connection bridging renderer settings, per-frame
// entrance offers, discontinuity history resets, status text, and fallback
// sync into the owning GrainLevelModule (inside src/VP-V/modules/repair/grain_split).
// Zero VRAM / zero GPU dispatches when grain_separation == Off or on Original.

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>
#include <VP-V/modules/motion/estimation/composed/ComposedVectors.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/grain_split/GrainTierPolicy.h>

#include <DebugLog.h>
#include <libplacebo/renderer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace Vpv
{
	namespace GrainSeparationHost
	{
		// F34 Must-Fix #1: Production IPairSource adapter bridging IVectorEngine (P2 FlowOf + CellTrust / CellTrustBackward)
		// and MotionValidity pair-valid checks into VpComposed::Product (kComposedVectors, id 34).
		class VectorEnginePairSource final : public VpComposed::IPairSource
		{
		public:
			using PairValidFn = std::function<bool(uint64_t a, uint64_t b)>;

			void Bind(const VpMotion::IVectorEngine* engine, PairValidFn pairValid, float trustTolEnginePx)
			{
				engine_ = engine;
				pairValid_ = std::move(pairValid);
				trustTolEnginePx_ = (std::isfinite(trustTolEnginePx) && trustTolEnginePx > 0.0f)
					? trustTolEnginePx
					: 2.0f;
			}

			bool Adjacent(uint64_t from, uint64_t to, VpComposed::PairField& out, std::string* why) const override
			{
				out = VpComposed::PairField{};
				if (engine_ == nullptr)
				{
					if (why) *why = "motion vector engine unavailable";
					return false;
				}
				const bool forward = (to == from + 1u);
				const bool backward = (from == to + 1u);
				if (!forward && !backward)
				{
					if (why) *why = "non-adjacent pair requested";
					return false;
				}
				const uint64_t lo = forward ? from : to;
				const uint64_t hi = forward ? to : from;
				if (engine_->PairSpansSlip(lo, hi))
				{
					if (why) *why = "pair spans motion slip";
					return false;
				}
				if (pairValid_ && !pairValid_(lo, hi))
				{
					if (why) *why = "motion validity rejected pair";
					return false;
				}
				VpMotion::FlowView fv;
				if (!engine_->FlowOf(hi, fv) || fv.from != lo || fv.to != hi
					|| fv.gridW <= 0 || fv.gridH <= 0 || !(fv.blockSize > 0.0))
				{
					if (why) *why = "P2 optical flow pair absent";
					return false;
				}
				const size_t cells = static_cast<size_t>(fv.gridW) * static_cast<size_t>(fv.gridH);
				const float* trustPtr = forward
					? fv.CellTrust(trustTolEnginePx_)
					: fv.CellTrustBackward(trustTolEnginePx_);
				if (trustPtr == nullptr)
				{
					if (why) *why = "P2 flow cell trust unavailable";
					return false;
				}
				const double ey = (fv.enginePxToSourceY > 0.0) ? fv.enginePxToSourceY : fv.enginePxToSource;
				const int16_t* raw = forward ? fv.rawForward : fv.rawBackward;
				const bool haveRaw = (raw != nullptr) && (fv.rawUnitsPerEnginePx > 0.0) && (fv.enginePxToSource > 0.0);
				const bool haveFloatFwd = forward && (fv.x != nullptr) && (fv.y != nullptr);
				if (!haveRaw && !haveFloatFwd)
				{
					if (why) *why = forward ? "P2 forward flow payload absent" : "P2 backward flow payload absent";
					return false;
				}
				out.gridW = fv.gridW;
				out.gridH = fv.gridH;
				out.cellPx = fv.blockSize;
				out.cellPxY = (fv.blockSizeY > 0.0) ? fv.blockSizeY : fv.blockSize;
				out.vx.resize(cells);
				out.vy.resize(cells);
				out.trust.resize(cells);
				if (haveRaw)
				{
					const double toSourceX = fv.enginePxToSource / fv.rawUnitsPerEnginePx;
					const double toSourceY = ey / fv.rawUnitsPerEnginePx;
					for (size_t i = 0; i < cells; ++i)
					{
						out.vx[i] = static_cast<float>(raw[i * 2] * toSourceX);
						out.vy[i] = static_cast<float>(raw[i * 2 + 1] * toSourceY);
						const float tr = (std::isfinite(trustPtr[i]) && trustPtr[i] > 0.0f) ? trustPtr[i] : 0.0f;
						out.trust[i] = tr;
					}
				}
				else
				{
					for (size_t i = 0; i < cells; ++i)
					{
						out.vx[i] = std::isfinite(fv.x[i]) ? fv.x[i] : 0.0f;
						out.vy[i] = std::isfinite(fv.y[i]) ? fv.y[i] : 0.0f;
						const float tr = (std::isfinite(trustPtr[i]) && trustPtr[i] > 0.0f) ? trustPtr[i] : 0.0f;
						out.trust[i] = tr;
					}
				}
				out.valid = true;
				return true;
			}

		private:
			const VpMotion::IVectorEngine* engine_ = nullptr;
			PairValidFn pairValid_;
			float trustTolEnginePx_ = 2.0f;
		};

		// F34 Must-Fix #1: Production kComposedVectors (id 34) owner fill on SkeletonMemo.
		// Catalog owner unit: "motion/estimation/composed" (ProductCatalog.h:186).
		// VariantKey axes served:
		//   plane  = 1 (Dir::Back) or 2 (Dir::Ahead)
		//   param0 = k (1..16)
		//   width/height = source luma size
		//   range  = explicit kRangeLimited / kRangeFull (kRangeUnstamped visibly refused)
		struct SerializedComposedFieldHeader
		{
			uint64_t seq = 0;
			uint64_t epoch = 0;
			int32_t step = 0;
			int32_t srcW = 0;
			int32_t srcH = 0;
			int32_t w = 0;
			int32_t h = 0;
			uint16_t k = 0;
			uint8_t dir = 0;
			uint8_t degraded = 0;
		};

		inline VpSkeleton::VariantKey ComposedVectorVariantFor(
			VpComposed::Dir dir, uint16_t k, int srcW, int srcH, uint8_t range)
		{
			VpSkeleton::VariantKey v;
			v.plane = (dir == VpComposed::Dir::Ahead) ? uint8_t(2) : uint8_t(1);
			v.width = static_cast<uint32_t>((std::max)(0, srcW));
			v.height = static_cast<uint32_t>((std::max)(0, srcH));
			v.param0 = k;
			v.range = range;
			return v;
		}

		inline bool SerializeComposedField(
			const VpComposed::Plane& field,
			std::vector<uint8_t>& outBytes)
		{
			if (field.w <= 0 || field.h <= 0 || field.step <= 0)
				return false;
			const size_t n = static_cast<size_t>(field.w) * static_cast<size_t>(field.h);
			if (field.dx.size() < n || field.dy.size() < n || field.trust.size() < n || field.unc.size() < n)
				return false;
			SerializedComposedFieldHeader hdr;
			hdr.seq = field.seq;
			hdr.epoch = field.epoch;
			hdr.step = field.step;
			hdr.srcW = field.srcW;
			hdr.srcH = field.srcH;
			hdr.w = field.w;
			hdr.h = field.h;
			hdr.k = field.k;
			hdr.dir = static_cast<uint8_t>(field.dir);
			hdr.degraded = field.degraded ? uint8_t(1) : uint8_t(0);
			const size_t floatBytes = n * sizeof(float);
			outBytes.resize(sizeof(SerializedComposedFieldHeader) + 4u * floatBytes);
			std::memcpy(outBytes.data(), &hdr, sizeof(hdr));
			uint8_t* dst = outBytes.data() + sizeof(hdr);
			std::memcpy(dst, field.dx.data(), floatBytes); dst += floatBytes;
			std::memcpy(dst, field.dy.data(), floatBytes); dst += floatBytes;
			std::memcpy(dst, field.trust.data(), floatBytes); dst += floatBytes;
			std::memcpy(dst, field.unc.data(), floatBytes);
			return true;
		}

		inline VpComposed::PlanePtr DeserializeComposedField(
			const uint8_t* data,
			size_t size)
		{
			if (data == nullptr || size < sizeof(SerializedComposedFieldHeader))
				return nullptr;
			SerializedComposedFieldHeader hdr;
			std::memcpy(&hdr, data, sizeof(hdr));
			if (hdr.w <= 0 || hdr.h <= 0 || hdr.step <= 0)
				return nullptr;
			const size_t n = static_cast<size_t>(hdr.w) * static_cast<size_t>(hdr.h);
			const size_t floatBytes = n * sizeof(float);
			if (size < sizeof(hdr) + 4u * floatBytes)
				return nullptr;
			auto p = std::make_shared<VpComposed::Plane>();
			p->seq = hdr.seq;
			p->epoch = hdr.epoch;
			p->step = hdr.step;
			p->srcW = hdr.srcW;
			p->srcH = hdr.srcH;
			p->w = hdr.w;
			p->h = hdr.h;
			p->k = hdr.k;
			p->dir = (hdr.dir == static_cast<uint8_t>(VpComposed::Dir::Ahead)) ? VpComposed::Dir::Ahead : VpComposed::Dir::Back;
			p->degraded = (hdr.degraded != 0u);
			p->dx.resize(n);
			p->dy.resize(n);
			p->trust.resize(n);
			p->unc.resize(n);
			const uint8_t* src = data + sizeof(hdr);
			std::memcpy(p->dx.data(), src, floatBytes); src += floatBytes;
			std::memcpy(p->dy.data(), src, floatBytes); src += floatBytes;
			std::memcpy(p->trust.data(), src, floatBytes); src += floatBytes;
			std::memcpy(p->unc.data(), src, floatBytes);
			return p;
		}

		class Connection
		{
		public:
			using SyncFallbackFn = std::function<void(const FallbackCatalog::Decision&)>;
			using PairValidFn = VectorEnginePairSource::PairValidFn;

			static constexpr const char* kComposedVectorsUnit = "motion/estimation/composed";

			Connection() : composedProduct_(&pairSource_) {}

			bool Active() const noexcept
			{
				return mode_.load(std::memory_order_acquire) != GrainLevel::GrainSeparationMode::Off;
			}

			std::string StatusShown() const
			{
				std::lock_guard<std::mutex> guard(statusMutex_);
				return status_;
			}

			// F34 M1/M2: ONE single source of truth for the declared back/ahead retention window of grain separation
			// (independent of motion or TD asking). Returns 0+0 when Off or on Original pathway.
			static GrainLevel::ResolvedWindow DeclaredWindowNeed(
				const VpvRenderer::Fields& settings,
				bool originalPathway,
				int queueAhead,
				bool lowLatency)
			{
				GrainLevel::ResolvedWindow w;
				if (originalPathway || settings.grainSeparation == GrainLevel::GrainSeparationMode::Off)
					return w;
				const GrainLevel::ActiveGrainTier tier = GrainLevel::TierForFixedMode(settings.grainSeparation);
				w = GrainLevel::ResolveWindow(tier, queueAhead, lowLatency);
				if (settings.grainSepNeighbours == "6")
				{
					w.back = (std::min)(w.back, 6);
					w.ahead = 0;
				}
				else if (settings.grainSepNeighbours == "8")
				{
					w.back = (std::min)(w.back, 6);
					w.ahead = (std::min)(w.ahead, 2);
				}
				else if (settings.grainSepNeighbours == "12")
				{
					w.back = (std::min)(w.back, 8);
					w.ahead = (std::min)(w.ahead, 4);
				}
				return w;
			}

			double LastOfferRateHz() const noexcept { return lastOfferRateHz_.load(std::memory_order_acquire); }
			double LastComposingMs() const noexcept { return lastComposingMs_.load(std::memory_order_acquire); }
			double LastNeighbourSplitMs() const noexcept { return lastNeighbourSplitMs_.load(std::memory_order_acquire); }

			// F34 M6: flush any deferred ForgetHistory / Release clear strictly on the render thread.
			void FlushPendingComposedClearOnRenderThread() const
			{
				if (pendingComposedClear_.exchange(false, std::memory_order_acq_rel))
				{
					composedProduct_.Invalidate();
					lastComposedEpoch_ = -1;
					lastRenderSeq_.store(0, std::memory_order_release);
				}
				if (pendingPairUnbind_.exchange(false, std::memory_order_acq_rel))
				{
					pairSource_.Bind(nullptr, nullptr, 2.0f);
				}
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
				cfg.hasExplicitNeighbourCap = false;
				if (settings.grainSepNeighbours == "6")
				{
					cfg.params.backFrames = 6;
					cfg.params.aheadFrames = 0;
					cfg.hasExplicitNeighbourCap = true;
				}
				else if (settings.grainSepNeighbours == "8")
				{
					cfg.params.backFrames = 6;
					cfg.params.aheadFrames = 2;
					cfg.hasExplicitNeighbourCap = true;
				}
				else if (settings.grainSepNeighbours == "12")
				{
					cfg.params.backFrames = 8;
					cfg.params.aheadFrames = 4;
					cfg.hasExplicitNeighbourCap = true;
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
				double fixedCostsMsOverride = -1.0,
				double conversionMs = 0.0) const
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
				offer.conversionMs = conversionMs;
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

			// F34 Must-Fix #1: Register the real production kComposedVectors (id 34) owner fill on `memo`
			// (backed by VpComposed::Product + VectorEnginePairSource). Safe to call repeatedly per frame.
			void EnsureComposedVectorsRegistered(VpSkeleton::SkeletonMemo* memo)
			{
				if (memo == nullptr)
					return;
				if (memo->HasOwnerFill(VpSkeleton::kComposedVectors, VpSkeleton::AcquireForm::Cpu))
					return;
				VpSkeleton::OwnerFill fill;
				fill.renderThreadOnly = true;
				fill.frameScoped = true;
				fill.requireRangeStamp = true;
				fill.variantAxes = VpSkeleton::VariantKey::kAxisPlane
					| VpSkeleton::VariantKey::kAxisSize
					| VpSkeleton::VariantKey::kAxisParam0
					| VpSkeleton::VariantKey::kAxisRange;
				fill.fill = [this](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool {
					FlushPendingComposedClearOnRenderThread();
					if (req.variant.range == VpSkeleton::kRangeUnstamped)
					{
						out.declineReason = "composed vectors: range_unstamped";
						return false;
					}
					if (req.variant.plane != 1u && req.variant.plane != 2u)
					{
						out.declineReason = "composed vectors: plane must be 1 (back) or 2 (ahead)";
						return false;
					}
					if (req.variant.param0 == 0u)
					{
						out.declineReason = "composed vectors: offset k must be >= 1";
						return false;
					}
					const VpComposed::Dir dir = (req.variant.plane == 2u) ? VpComposed::Dir::Ahead : VpComposed::Dir::Back;
					VpComposed::PlanePtr plane;
					std::string why;
					const VpComposed::Got got = composedProduct_.Acquire(req.seq, dir, req.variant.param0, plane, &why);
					if (got != VpComposed::Got::Ok || !plane)
					{
						out.declineReason = why.empty() ? std::string(VpComposed::GotName(got)) : why;
						return false;
					}
					if (!SerializeComposedField(*plane, out.bytes))
					{
						out.declineReason = "composed vectors: failed to serialize composed plane";
						return false;
					}
					return true;
				};
				(void)memo->RegisterOwnerFill(
					VpSkeleton::kComposedVectors, VpSkeleton::AcquireForm::Cpu, kComposedVectorsUnit, std::move(fill));
			}

			// F34 Must-Fix #1 + M3 + S3 + S7: Populate TemporalFrameOffer::neighbours through the REAL host path:
			//   - Composed vectors via kComposedVectors (id 34) on SkeletonMemo (VpComposed::Product + VectorEnginePairSource)
			//   - Kept single-frame D band via kP10dSingleSplitD (id 39, Scope::Window) FIRST — 0 re-splits & 0 P13 lookups on hit!
			//   - Fallback when kP10dSingleSplitD is unregistered: P13 source luma + P10 single-frame split (kSplitLawSingle).
			// Strictly bounded by the settled window (back, ahead). Tracks exact miss causes (S3) and composing/split time (S7).
			void PopulateNeighboursFromHost(
				const void* host,
				VpSkeleton::SkeletonMemo* memo,
				const VpMotion::IVectorEngine* engine,
				const PairValidFn& pairValid,
				uint64_t sourceSequence,
				int srcW,
				int srcH,
				pl_color_levels sourceLevels,
				int motionEpoch,
				bool resetOrFade,
				bool lowLatency,
				double consistencyPx,
				const GrainLevel::ResolvedWindow& settledWindow,
				std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput>& outNeighbours,
				int srcBits = 10,
				GrainLevel::NeighbourMissCounts* outMisses = nullptr,
				double* outComposingMs = nullptr,
				double* outNeighbourSplitMs = nullptr,
				const GrainSplit::Gpu::ActiveRect& activeRect = GrainSplit::Gpu::ActiveRect{},
				bool isPreOffer = false)
			{
				outNeighbours.clear();
				if (outMisses) *outMisses = GrainLevel::NeighbourMissCounts{};
				if (outComposingMs) *outComposingMs = 0.0;
				if (outNeighbourSplitMs) *outNeighbourSplitMs = 0.0;
				FlushPendingComposedClearOnRenderThread();
				if (memo == nullptr || engine == nullptr || sourceSequence == 0u || srcW <= 0 || srcH <= 0)
					return;
				if (resetOrFade)
				{
					if (!isPreOffer)
					{
						composedProduct_.Invalidate();
						lastComposedEpoch_ = motionEpoch;
						lastRenderSeq_.store(0, std::memory_order_release);
					}
					return;
				}
				if (motionEpoch != lastComposedEpoch_)
				{
					composedProduct_.Invalidate();
					lastComposedEpoch_ = motionEpoch;
					lastRenderSeq_.store(0, std::memory_order_release);
				}
				const int wantBack = (std::max)(0, settledWindow.back);
				const int wantAhead = lowLatency ? 0 : (std::max)(0, settledWindow.ahead);
				if (wantBack == 0 && wantAhead == 0)
					return;

				const float trustTol = static_cast<float>(
					(std::isfinite(consistencyPx) && consistencyPx > 0.0) ? consistencyPx : 2.0);
				pairSource_.Bind(engine, pairValid, trustTol);
				composedProduct_.SetSourceSize(srcW, srcH);
				composedProduct_.SetMode(lowLatency);
				composedProduct_.Activate(VpComposed::Reader::P10gGrainLevel, true);
				VpComposed::Need stdNeed;
				stdNeed.back = static_cast<uint16_t>((std::min)(wantBack, static_cast<int>(VpComposed::kBackCeiling)));
				stdNeed.ahead = static_cast<uint16_t>((std::min)(wantAhead, static_cast<int>(VpSkeleton::kAheadCeiling)));
				VpComposed::Need llNeed;
				llNeed.back = static_cast<uint16_t>((std::min)(wantBack, static_cast<int>(VpComposed::kBackCeiling)));
				llNeed.ahead = 0u;
				composedProduct_.SetNeed(VpComposed::Reader::P10gGrainLevel, stdNeed, llNeed);
				composedProduct_.SetWindow(
					static_cast<unsigned>(wantAhead),
					static_cast<unsigned>(wantBack));
				EnsureComposedVectorsRegistered(memo);

				const uint8_t cvRange = GrainSplit::Gpu::RangeStampOf(sourceLevels);
				if (cvRange == VpSkeleton::kRangeUnstamped)
					return;
				const double p10Scale = GrainSplit::Gpu::LumaSplitScaleForHeight(srcH);
				const int p10B = GrainSplit::Gpu::BlockFor(p10Scale);
				const int safeSrcBits = (srcBits >= 1 && srcBits <= 16) ? srcBits : 10;
				const bool hasKeptD = memo->HasOwnerFill(VpSkeleton::kP10dSingleSplitD, VpSkeleton::AcquireForm::Gpu);

				double totalComposingMs = 0.0;
				double totalSplitMs = 0.0;
				GrainLevel::NeighbourMissCounts misses;

				auto tryAddNeighbour = [&](VpComposed::Dir dir, int k) -> bool {
					if (dir == VpComposed::Dir::Back && sourceSequence <= static_cast<uint64_t>(k))
						return false;
					const uint64_t nbSeq = (dir == VpComposed::Dir::Back)
						? (sourceSequence - static_cast<uint64_t>(k))
						: (sourceSequence + static_cast<uint64_t>(k));

					// 1. Acquire composed vectors through the real kComposedVectors (id 34) skeleton memo path.
					const auto cvT0 = std::chrono::steady_clock::now();
					const VpSkeleton::VariantKey cvKey = ComposedVectorVariantFor(
						dir, static_cast<uint16_t>(k), srcW, srcH, cvRange);
					const VpSkeleton::AcquireResult cvRes = memo->Acquire(
						VpSkeleton::kComposedVectors, sourceSequence, VpSkeleton::AcquireForm::Cpu, cvKey);
					totalComposingMs += std::chrono::duration<double, std::milli>(
						std::chrono::steady_clock::now() - cvT0).count();
					if (!cvRes.Ok() || cvRes.cpu == nullptr || cvRes.cpuBytes == 0u)
					{
						++misses.missingVectors;
						return false;
					}
					VpComposed::PlanePtr composedPlane = DeserializeComposedField(cvRes.cpu, cvRes.cpuBytes);
					if (!composedPlane || composedPlane->w <= 0 || composedPlane->h <= 0 || composedPlane->step <= 0)
					{
						++misses.missingVectors;
						return false;
					}

					// 2. M3 FAST PATH: Acquire kept single-frame D plane (kP10dSingleSplitD, id 39) directly!
					// On cache hit: 0 P13 lookups, 0 P10 splits, 0 D-extractions, 0 m_nbDCache allocations.
					if (hasKeptD)
					{
						const auto spT0 = std::chrono::steady_clock::now();
						const VpSkeleton::VariantKey dKey = GrainSplit::Gpu::SingleSplitDVariantFor(
							srcW, srcH, p10Scale, safeSrcBits, activeRect, uint8_t(0), cvRange);
						const VpSkeleton::AcquireResult dRes = memo->Acquire(
							VpSkeleton::kP10dSingleSplitD, nbSeq, VpSkeleton::AcquireForm::Gpu, dKey);
						if (dRes.status == VpSkeleton::AcquireStatus::FilledAtRead)
						{
							totalSplitMs += std::chrono::duration<double, std::milli>(
								std::chrono::steady_clock::now() - spT0).count();
						}
						const GrainSplit::Gpu::SingleSplitDFrame* df = GrainSplit::Gpu::SingleSplitDFrameOf(dRes);
						if (dRes.Ok() && df != nullptr && df->dTex != nullptr
							&& df->w == srcW && df->h == srcH
							&& df->splitLaw == VpSkeleton::kSplitLawSingle)
						{
							GrainSplit::LevelGpu::TemporalNeighbourInput nb;
							nb.dTex = df->dTex;
							nb.flow.ownedPlane = composedPlane;
							nb.flow.flowStepPx = composedPlane->step;
							nb.flow.bilinear = true;
							nb.epoch = motionEpoch;
							nb.offset = (dir == VpComposed::Dir::Back) ? -k : k;
							nb.repeatFact = GrainLevel::RepeatFact::Unknown;
							nb.activeX0 = df->active.x0;
							nb.activeY0 = df->active.y0;
							nb.activeX1 = df->active.x1;
							nb.activeY1 = df->active.y1;
							nb.dPin = dRes.pin;
							outNeighbours.push_back(std::move(nb));
							return true;
						}
						if (dRes.cause == VpSkeleton::AcquireCause::OverBudget
							|| dRes.cause == VpSkeleton::AcquireCause::NoLedgerGrant)
						{
							++misses.memory;
							return false;
						}
						++misses.pictureNotKept;
						return false;
					}

					// 3. Fallback when kP10dSingleSplitD is not registered (e.g. legacy unit test):
					// acquire neighbour source luma plane from P13 and single-frame P10 split (kSplitLawSingle).
					pl_tex nbLuma = nullptr;
					const Vpv::Capture::SourcePlaneSet* nbFacts = nullptr;
					std::shared_ptr<const void> lumaPin;
					const VpSkeleton::AcquireResult p13Res = memo->Acquire(
						VpSkeleton::kP13SourceRing, nbSeq, VpSkeleton::AcquireForm::Gpu);
					if (p13Res.Ok() && p13Res.gpu.resource != nullptr)
					{
						nbFacts = Vpv::Capture::SourcePlanes::FactsOf(p13Res);
						nbLuma = static_cast<pl_tex>(p13Res.gpu.resource);
						lumaPin = p13Res.pin;
					}
					else if (host != nullptr)
					{
						const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> sp =
							Vpv::Capture::SourcePlanes::Find(host, nbSeq);
						if (sp && sp->tex[0] != nullptr)
						{
							nbFacts = sp.get();
							nbLuma = sp->tex[0];
							lumaPin = sp;
						}
					}
					if (nbLuma == nullptr || nbFacts == nullptr || nbFacts->rgb
						|| nbLuma->params.w != srcW || nbLuma->params.h != srcH
						|| nbLuma->params.format == nullptr)
					{
						if (p13Res.cause == VpSkeleton::AcquireCause::OverBudget
							|| p13Res.cause == VpSkeleton::AcquireCause::NoLedgerGrant)
							++misses.memory;
						else
							++misses.pictureNotKept;
						return false;
					}

					// Acquire neighbour single-frame P10 split (kSplitLawSingle: never self-feed Multi!).
					const int nbDepth = GrainSplit::LevelGpu::ColorDepthOf(nbFacts->repr.bits, nbLuma->params.format);
					const uint8_t nbRange = GrainSplit::Gpu::RangeStampOf(nbFacts->repr.levels, nbFacts->fullRange);
					if (nbRange == VpSkeleton::kRangeUnstamped)
					{
						++misses.filtered;
						return false;
					}
					const GrainSplit::Gpu::ActiveRect nbRect = GrainSplit::Gpu::ActiveRectFromCrop(
						nbFacts->crop.x0, nbFacts->crop.y0, nbFacts->crop.x1, nbFacts->crop.y1, srcW, srcH);
					const auto spT0 = std::chrono::steady_clock::now();
					const VpSkeleton::VariantKey nbP10Key = GrainSplit::Gpu::VariantFor(
						srcW, srcH, p10Scale, nbDepth, nbRect, uint8_t(0), nbRange,
						VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
					const VpSkeleton::AcquireResult nbP10Res = memo->Acquire(
						VpSkeleton::kP10GrainSplit, nbSeq, VpSkeleton::AcquireForm::Gpu, nbP10Key);
					if (nbP10Res.status == VpSkeleton::AcquireStatus::FilledAtRead)
					{
						totalSplitMs += std::chrono::duration<double, std::milli>(
							std::chrono::steady_clock::now() - spT0).count();
					}
					const GrainSplit::Gpu::Frame* nbGs = GrainSplit::Gpu::FrameOf(nbP10Res);
					if (!nbP10Res.Ok() || nbGs == nullptr || nbGs->splitLaw != VpSkeleton::kSplitLawSingle)
					{
						if (nbP10Res.cause == VpSkeleton::AcquireCause::OverBudget
							|| nbP10Res.cause == VpSkeleton::AcquireCause::NoLedgerGrant)
							++misses.memory;
						else
							++misses.pictureNotKept;
						return false;
					}

					const double nbCu = VpvGpu::CodeUnit(nbLuma, nbFacts->repr.bits, nbDepth);
					float nbNScale = 1.0f;
					bool nbFits = (GrainSplit::Gpu::CheckFit(nbGs, srcW, srcH, p10B, p10Scale, nbCu, 0, nbSeq, nbRect)
						== GrainSplit::Gpu::FitResult::Fits);
					const bool nbCropped = !GrainSplit::Gpu::IsFull(nbRect, srcW, srcH);
					if (!nbFits && nbP10Res.source == VpSkeleton::AcquireSource::LaneSlot
						&& (nbDepth == 8 || nbDepth == 12 || nbDepth == 16) && !nbFacts->fullRange && !nbCropped
						&& nbLuma->params.format->type == PL_FMT_UNORM && nbLuma->params.format->num_components == 1)
					{
						const int compDepth = nbLuma->params.format->component_depth[0];
						const int sampleDepth = nbFacts->repr.bits.sample_depth > 0 ? nbFacts->repr.bits.sample_depth : compDepth;
						const int bitShift = nbFacts->repr.bits.bit_shift;
						const double q6Cu = 64.0 / 65535.0;
						if (GrainSplit::LevelGpu::MatchesQ6TapLaw(nbDepth, compDepth, sampleDepth, bitShift, nbCu)
							&& GrainSplit::Gpu::CheckFit(nbGs, srcW, srcH, p10B, p10Scale, q6Cu, 0, nbSeq, nbRect)
								== GrainSplit::Gpu::FitResult::Fits)
						{
							const double ds = GrainSplit::DepthScale(nbDepth);
							nbNScale = static_cast<float>(ds * ds);
							nbFits = true;
						}
					}
					if (!nbFits)
					{
						++misses.filtered;
						return false;
					}

					GrainSplit::LevelGpu::TemporalNeighbourInput nb;
					nb.lumaTex = nbLuma;
					nb.split = nbGs;
					nb.lumaComponent = 0;
					nb.lumaCodeUnit = nbCu;
					nb.nScale = nbNScale;
					nb.flow.ownedPlane = composedPlane;
					nb.flow.flowStepPx = composedPlane->step;
					nb.flow.bilinear = true;
					nb.epoch = motionEpoch;
					nb.offset = (dir == VpComposed::Dir::Back) ? -k : k;
					nb.repeatFact = GrainLevel::RepeatFact::Unknown;
					nb.activeX0 = nbRect.x0;
					nb.activeY0 = nbRect.y0;
					nb.activeX1 = nbRect.x1;
					nb.activeY1 = nbRect.y1;
					nb.lumaPin = std::move(lumaPin);
					nb.splitPin = nbP10Res.pin;
					outNeighbours.push_back(std::move(nb));
					return true;
				};

				for (int k = 1; k <= wantBack; ++k)
				{
					if (!tryAddNeighbour(VpComposed::Dir::Back, k))
						break;
				}
				for (int k = 1; k <= wantAhead; ++k)
				{
					if (!tryAddNeighbour(VpComposed::Dir::Ahead, k))
						break;
				}
				// H2: keep composedProduct_.Prune watermark anchored to the render-current sourceSequence
				// so pre-offered early frame B (t+1) never prematurely drops neighbours needed by in-flight frame A (t).
				if (!isPreOffer)
				{
					lastRenderSeq_.store(sourceSequence, std::memory_order_release);
					const uint64_t keepFrom = (sourceSequence > static_cast<uint64_t>(wantBack + 2))
						? (sourceSequence - static_cast<uint64_t>(wantBack + 2))
						: 0u;
					composedProduct_.Prune(keepFrom, sourceSequence + static_cast<uint64_t>(wantAhead + 2));
				}
				else
				{
					const uint64_t anchor = lastRenderSeq_.load(std::memory_order_acquire);
					if (anchor > 0u)
					{
						const uint64_t keepFrom = (anchor > static_cast<uint64_t>(wantBack + 2))
							? (anchor - static_cast<uint64_t>(wantBack + 2))
							: 0u;
						const uint64_t keepTo = (std::max)(anchor, sourceSequence) + static_cast<uint64_t>(wantAhead + 2);
						composedProduct_.Prune(keepFrom, keepTo);
					}
				}

				lastComposingMs_.store(totalComposingMs, std::memory_order_release);
				lastNeighbourSplitMs_.store(totalSplitMs, std::memory_order_release);
				if (outMisses) *outMisses = misses;
				if (outComposingMs) *outComposingMs = totalComposingMs;
				if (outNeighbourSplitMs) *outNeighbourSplitMs = totalSplitMs;
			}

			const VpComposed::Product& ComposedProduct() const { return composedProduct_; }

			void OnSettingsApplied(
				const void* host,
				const VpvRenderer::Fields& settings,
				bool originalPathway,
				int queueAhead,
				bool lowLatency,
				const SyncFallbackFn& syncFallback)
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
						gm->SetPreOfferCallback(host, nullptr);
						gm->ReleaseTemporalOnOriginalSwitch(host, nullptr);
						gm->ForgetTemporalHistory(host);
						pendingComposedClear_.store(true, std::memory_order_release);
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
				double fixedCostsMsOverride = -1.0,
				double conversionMs = 0.0,
				std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> neighbours = {},
				bool hasSettledWindow = false,
				GrainLevel::ResolvedWindow settledWindow = {},
				GrainLevel::NeighbourMissCounts neighbourMisses = {},
				double composingMs = 0.0,
				double neighbourSplitMs = 0.0,
				bool isPreOffer = false)
			{
				if (mode_.load(std::memory_order_acquire) == GrainLevel::GrainSeparationMode::Off)
					return;
				if (sourceRateHz > 0.0)
					lastOfferRateHz_.store(sourceRateHz, std::memory_order_release);
				GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule();
				if (!gm)
					return;
				GrainSplit::LevelGpu::TemporalFrameOffer offer = BuildFrameOfferBase(
					sourceRateHz, nowMs, queueAhead, lowLatency, discontinuity, confirmedCut,
					motionEpoch, motionEngineOn, confirmedFade, wantPixelOutputs,
					delayBudgetMs, displayHz, signalHz, swapchainFrames, uploadMs, motionMs, fixedCostsMsOverride, conversionMs);
				offer.pairTrusted = (prevBackwardFlowTex != nullptr) && pairTrusted;
				offer.neighbours = std::move(neighbours);
				offer.hasSettledWindow = hasSettledWindow;
				offer.settledWindow = settledWindow;
				offer.neighbourMisses = neighbourMisses;
				offer.composingMs = composingMs;
				offer.neighbourSplitMs = neighbourSplitMs;
				offer.isPreOffer = isPreOffer;
				offer.isPreOffer = isPreOffer;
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
				double fixedCostsMsOverride = -1.0,
				double conversionMs = 0.0,
				std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> neighbours = {},
				bool hasSettledWindow = false,
				GrainLevel::ResolvedWindow settledWindow = {},
				GrainLevel::NeighbourMissCounts neighbourMisses = {},
				double composingMs = 0.0,
				double neighbourSplitMs = 0.0,
				bool isPreOffer = false)
			{
				if (mode_.load(std::memory_order_acquire) == GrainLevel::GrainSeparationMode::Off)
					return;
				if (sourceRateHz > 0.0)
					lastOfferRateHz_.store(sourceRateHz, std::memory_order_release);
				GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule();
				if (!gm)
					return;
				GrainSplit::LevelGpu::TemporalFrameOffer offer = BuildFrameOfferBase(
					sourceRateHz, nowMs, queueAhead, lowLatency, discontinuity, confirmedCut,
					motionEpoch, motionEngineOn, confirmedFade, wantPixelOutputs,
					delayBudgetMs, displayHz, signalHz, swapchainFrames, uploadMs, motionMs, fixedCostsMsOverride, conversionMs);
				const size_t n = (prevBackwardPlane.w > 0 && prevBackwardPlane.h > 0)
					? static_cast<size_t>(prevBackwardPlane.w) * static_cast<size_t>(prevBackwardPlane.h)
					: 0u;
				const bool validPlane = pairTrusted && n > 0u && prevBackwardPlane.step > 0 &&
					prevBackwardPlane.dx.size() >= n && prevBackwardPlane.dy.size() >= n && prevBackwardPlane.trust.size() >= n;
				offer.pairTrusted = validPlane;
				offer.neighbours = std::move(neighbours);
				offer.hasSettledWindow = hasSettledWindow;
				offer.settledWindow = settledWindow;
				offer.neighbourMisses = neighbourMisses;
				offer.composingMs = composingMs;
				offer.neighbourSplitMs = neighbourSplitMs;
				offer.isPreOffer = isPreOffer;
				if (validPlane)
				{
					const int stepPx = prevBackwardPlane.step;
					offer.prevFlow.ownedPlane = std::make_shared<const VpComposed::Plane>(std::move(prevBackwardPlane));
					offer.prevFlow.flowStepPx = stepPx;
					offer.prevFlow.bilinear = true;
				}
				gm->OfferTemporalFrame(host, sourceSequence, offer);
			}

			// F34 M6: safe to call off the render thread (queue flush/reset/state change). Sets an atomic flag
			// drained on the render thread at the next offer/frame instead of mutating composedProduct_ unlocked.
			void ForgetHistory(const void* host) const
			{
				prevConfirmedFade_.store(false, std::memory_order_release);
				pendingComposedClear_.store(true, std::memory_order_release);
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
				// F34 M6: defer composedProduct_ map clear & pairSource_ unbind to the render thread via atomic flags.
				pendingComposedClear_.store(true, std::memory_order_release);
				pendingPairUnbind_.store(true, std::memory_order_release);
				if (GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule())
				{
					GrainSplit::LevelGpu::TemporalRuntimeConfig offCfg;
					offCfg.mode = GrainLevel::GrainSeparationMode::Off;
					gm->SetPreOfferCallback(host, nullptr);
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
			mutable std::atomic<bool> pendingComposedClear_{ false };
			mutable std::atomic<bool> pendingPairUnbind_{ false };
			std::atomic<double> lastOfferRateHz_{ 0.0 };
			mutable std::atomic<uint64_t> lastRenderSeq_{ 0 };
			mutable std::atomic<double> lastComposingMs_{ 0.0 };
			mutable std::atomic<double> lastNeighbourSplitMs_{ 0.0 };
			mutable VectorEnginePairSource pairSource_;
			mutable VpComposed::Product composedProduct_;
			mutable int lastComposedEpoch_ = -1;
			mutable std::mutex statusMutex_;
			std::string status_;
			std::string lastNotice_;
		};
	}
}
