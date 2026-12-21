// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "MotionHostHelpers.h"
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectOverlay.h>

#include <DebugLog.h>
#include <VP-V/core/lib/GeneralRateLog.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/input/queue_timing/PulldownDetector.h>
#include <VP-V/modules/input/signal/ResyncCallSites.h>
#include <VP-V/modules/motion/consumers/DejudderHistory.h>
#include <VP-V/modules/motion/estimation/DitherVectorSource.h>
#include <VP-V/modules/motion/estimation/global_model/CameraAccessor.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraExtension.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraPhaseInterp.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>
#include <VP-V/modules/output/dither/DitherSlot.h>
#include <VP-V/modules/output/dither/SigmaDeltaVectors.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/sampling.h>

namespace Vpv
{
	namespace MotionHost
	{
		bool MotionVectorsRun(const PipelineSlots::Registry& pipelineSlots)
		{
			return pipelineSlots.Runs(PipelineSlots::Id::MotionEstimation) &&
				pipelineSlots.Runs(PipelineSlots::Id::MotionVectorDelivery);
		}

		bool DitherVectorsSupported(const PipelineSlots::Registry& pipelineSlots)
		{
			return DitherSlot::VectorsWanted(pipelineSlots.Runs(PipelineSlots::Id::OutputDither), SigmaDeltaVectorsSupported());
		}

		VectorDemand::Input BuildVectorDemandInput(const VectorDemandHost& h, bool interlaced)
		{
			using C = VectorDemand::Consumer;
			VectorDemand::Input in;
			in.enabled = h.activeSettings.vectorDemand;
			in.slotsRun = MotionVectorsRun(h.pipelineSlots);
			in.lowLatency = h.lowLatency;
			in.latencyMode = h.latencyMode;
			in.queueAheadCapacity = h.queueAheadCapacity;
			in.smoothMotion = h.smoothMotionEngine || h.temporalMixing;
			in.interlaced = interlaced;
			// Stable while smooth motion mixes (Active() flips with each drawn mix); interlaced-only temporal frames count.
			const bool temporal = h.smoothMotionEngine || (h.temporalActive && !h.temporalMixing);
			auto want = [&in](C c, bool on) { in.wants[static_cast<int>(c)] = on; };
			want(C::DejudderExtras, h.activeSettings.dejudderStrength > 0.0 || h.activeSettings.dejudderStrengthEven > 0.0);
			want(C::Interpolator, h.activeSettings.interpolation != InterpolationPolicy::Mode::Off);
			want(C::HiccupRepair, h.activeSettings.interpolationFillGaps);
			want(C::OcclusionMask, h.activeSettings.occlusionMask);
			want(C::SigmaDelta, h.sigmaDeltaRanLast && h.ditherVectorsSupported);
			want(C::GrainMap, h.adaptiveGrainMapWanted);
			want(C::DebandHold, h.activeSettings.debandVp != "off" && h.pipelineSlots.Runs(PipelineSlots::Id::RepairDeband) && !temporal);
			want(C::DetailPulse, (h.activeSettings.detailPulseStabilise || h.activeSettings.textureRestore) && !temporal);
			want(C::EntranceSegment, h.entranceOnce);
			want(C::SourceMonitorPan, h.activeSettings.sourceResolution == "auto");
			want(C::MotionIntent, h.motionIntentActive);
			want(C::TemporalDetail, h.temporalDetailActive);
			return in;
		}

		bool SameGeometry(const DejudderRendered::Geometry& a, const DejudderRendered::Geometry& b)
		{
			auto same = [](const pl_rect2df& x, const pl_rect2df& y)
			{
				return std::fabs(x.x0 - y.x0) < 0.01f && std::fabs(x.y0 - y.y0) < 0.01f &&
					std::fabs(x.x1 - y.x1) < 0.01f && std::fabs(x.y1 - y.y1) < 0.01f;
			};
			if (!same(a.sourceCrop, b.sourceCrop) || !same(a.targetCrop, b.targetCrop) || a.nls.valid != b.nls.valid ||
				a.numHolds != b.numHolds || a.hasActiveSourceRect != b.hasActiveSourceRect ||
				(a.hasActiveSourceRect && !same(a.activeSourceRect, b.activeSourceRect)))
				return false;
			if (a.nls.valid && (!same(a.nlsDomain, b.nlsDomain) || a.nls.curve != b.nls.curve || a.nls.geometry != b.nls.geometry ||
				a.nls.xScale != b.nls.xScale || a.nls.yScale != b.nls.yScale || a.nls.xProtect != b.nls.xProtect ||
				a.nls.yProtect != b.nls.yProtect))
				return false;
			for (int i = 0; i < a.numHolds && i < DejudderRendered::Geometry::kMaxHolds; ++i)
				if (!same(a.holds[i], b.holds[i]))
					return false;
			if (a.numFastObjects != b.numFastObjects)
				return false;
			for (int i = 0; i < a.numFastObjects && i < DejudderRendered::Geometry::kMaxFastObjects; ++i)
			{
				const DejudderRendered::Geometry::FastObjectWarpCapsule& fa = a.fastObjects[static_cast<size_t>(i)];
				const DejudderRendered::Geometry::FastObjectWarpCapsule& fb = b.fastObjects[static_cast<size_t>(i)];
				if (std::fabs(fa.p0X - fb.p0X) > 0.01f || std::fabs(fa.p0Y - fb.p0Y) > 0.01f ||
					std::fabs(fa.pShiftX - fb.pShiftX) > 0.01f || std::fabs(fa.pShiftY - fb.pShiftY) > 0.01f ||
					std::fabs(fa.radiusPx - fb.radiusPx) > 0.01f ||
					std::fabs(fa.h0X - fb.h0X) > 0.01f || std::fabs(fa.h0Y - fb.h0Y) > 0.01f ||
					std::fabs(fa.hShiftX - fb.hShiftX) > 0.01f || std::fabs(fa.hShiftY - fb.hShiftY) > 0.01f)
					return false;
			}
			return true;
		}

		float AdaptiveFallbackFramePeriod(double customHookRefreshHz)
		{
			static GeneralRate::FallbackNotice fallback;   // fixed-constant batch B7 2026-10-18: logged
			return GeneralRate::NoteFallback(fallback, customHookRefreshHz > 0.0, "custom hook frame time", 24.0) ? // GENERAL-REF: measured-rate fallback reported via GeneralRate::NoteFallback
				static_cast<float>(1.0 / customHookRefreshHz) : 1.0f / 24.0f; // GENERAL-REF: measured-rate fallback reported via GeneralRate::NoteFallback
		}

		::Dejudder::Settings RenderedWarpSettings(const ::Dejudder::MotionWarp& dejudder, int outputHeight)
		{
			::Dejudder::Settings s = dejudder.EffectiveSettings();
			const float refH = dejudder.GetSettings().referenceHeight;
			s.holdFeatherPx = dejudder.GetSettings().holdFeatherPx *
				(outputHeight > 0 && refH > 0.0f ? static_cast<float>(outputHeight) / refH : 1.0f);
			return s;
		}

		double SourceRateHz(double pulldownFilmHz, double displayModeRefreshHz)
		{
			if (std::isfinite(pulldownFilmHz) && pulldownFilmHz > 0.0)
				return pulldownFilmHz;
			return (std::isfinite(displayModeRefreshHz) && displayModeRefreshHz > 0.0)
				? displayModeRefreshHz : 0.0;
		}

		void RequestMotionInvalidate(MotionValidity::State& motionValidity,
			VpFrameAnalysis::Host& frameAnalysis, MotionValidity::Cause cause)
		{
			motionValidity.Invalidate(cause);
			frameAnalysis.OnDiscontinuity(static_cast<int>(cause));   // WP-23: the one shared epoch
		}

		void ApplyResyncLibplaceboFlush(VpResync::Shadow& resync, VpResync::Drive& resyncDrive,
			pl_renderer renderer, bool originalPathway, unsigned long long& flushCount,
			uint64_t sourceSequence, const std::function<void()>& clearTemporal)
		{
			if ((VpResync::TakeIfDriving(resync, resyncDrive, VpResync::Reader::Libplacebo) & VpIndicator::Bit(VpIndicator::kFull)) == 0 ||
				!renderer || originalPathway)
				return;
			pl_renderer_flush_cache(renderer);
			if (clearTemporal)
				clearTemporal();   // retained frames borrow the flushed cache (as the DV matrix recycle)
			++flushCount;
			if (flushCount <= 20 || (flushCount & (flushCount - 1)) == 0)
				DebugLog::Log("Resync (on): FULL at source frame %llu - libplacebo frame-mix cache and detected peak flushed (%llu so far)",
					static_cast<unsigned long long>(sourceSequence), static_cast<unsigned long long>(flushCount));
		}

		void ApplyMotionInvalidate(MotionInvalidateHost& h)
		{
			MotionValidity::Pending pending;
			const bool epochMoved = h.vectorEngine.TakeInvalidation(pending);
			if (!VpMotion::TakeDejudderHistoryAction(h.resync.Driving(), epochMoved, pending, h.vectorEngine.motionResyncReaders))
				return;
			if (h.endSnapshotLease)
				h.endSnapshotLease();
			if (pending.release)
			{
				if (h.releaseDejudder)
					h.releaseDejudder();
				h.motionEngineWarmPending = true;   // H3 F4: a new source loads the idle engine again
			}
			else
			{
				if (h.dejudder)
					h.dejudder->ForgetHistory();
				h.dejudderAhead.Reset();
				if (h.clearAheadPayload)
					h.clearAheadPayload();
				h.dejudderExtras.dejudderMaskSequence[0] = h.dejudderExtras.dejudderMaskSequence[1] = 0;
			}
			h.dejudderExtras.dejudderMaskEpoch[0] = h.dejudderExtras.dejudderMaskEpoch[1] = 0;
			h.dejudderEstimatedSequence = 0;
			h.dejudderEstimatedEpoch = 0;
			h.dejudderLiveFieldFrom = 0;
			h.vectorEngine.motionSegment.Retract(VpMotion::Direction::Forward);
			h.adaptiveDownscale.ForgetMap();
			h.debander.ForgetHold();
			h.detailPulse.Forget();      // detail restore: both histories restart (docs/VP-detail-restore.md)
			h.textureRestore.Forget();
			if (epochMoved)
				h.vectorEngine.LogInvalidation(pending);
		}

		void BuildSigmaDeltaVectorsWithoutExtras(DitherVectorsHost& h, uint64_t sourceSequence, uint64_t nextSourceSequence)
		{
			h.dejudderExtras.dejudderNextVectorsSequence = 0;
			h.dejudderExtras.dejudderNextVectorsFrom = 0;   // GEM-SD-VECTORS MUST-2: cleared here, set when mapped (CoreSegments.inl CarryValid reads it)
			h.dejudderExtras.ditherNextGate.Clear();
			namespace DV = VpMotion::DitherVectors;
			DV::Facts facts;
			double motionCompensation = 0.0;
			// No sigma-delta loaded (no quantiser, or one without the parameter): nothing to decide (step None, not "static"). The
			// CONFIGURED value (rule / owner default 1), not this frame's validity override (RunDejudderPolicy's gate).
			const bool quantizer = h.customHooks.QuantizerConfigured("motion_compensation", motionCompensation);
			facts.slotRuns = h.pipelineSlots.Runs(PipelineSlots::Id::OutputDither) && quantizer;
			facts.patch = SigmaDeltaVectorsSupported();
			facts.motionCompensation = motionCompensation >= 0.5;
			facts.served = h.vectorDemand.Serves(VectorDemand::Consumer::SigmaDelta);
			facts.engineStateOff = h.vectorEngine.State().state == VectorDemand::MotionEngineState::Off;   // doc 91 D (lead 5 ruling)
			facts.sequences = sourceSequence != 0 && nextSourceSequence != 0;
			facts.timelineDrew = h.interpolating || h.vpTimelineActive;   // the timeline / hiccup repair drew refreshes: A was not at shift 0
			facts.matcher = h.dejudder != nullptr;
			facts.geometryValid = h.dejudderExtras.dejudderGeometryValid;
			VpMotion::VerifiedField field;
			if (facts.sequences && facts.matcher)
			{
				facts.engineField = h.vectorEngine.FieldOf(nextSourceSequence, field) && field.pairFrom == sourceSequence;
				facts.pairServes = h.motionValidity.PairServes(sourceSequence, nextSourceSequence, h.dejudderEstimatedEpoch, h.dejudderEstimatedEpoch);
				facts.span = h.motionValidity.SpanStatus(sourceSequence, nextSourceSequence);
				facts.onDemandServed = h.vectorEngine.OnDemandServed(sourceSequence, nextSourceSequence);
				facts.onDemandCause = h.vectorEngine.OnDemandLastCause();
				facts.matcherLive = h.liveFieldFor ? h.liveFieldFor(sourceSequence) : false;
			}
			DV::Choice choice = DV::Choose(facts);
			bool mapped = false;
			if (choice.Reuses() && h.d3d11 && h.d3d11->gpu)
			{
				const int w = static_cast<int>(std::lround(std::fabs(h.dejudderExtras.dejudderGeometry.targetCrop.x1 - h.dejudderExtras.dejudderGeometry.targetCrop.x0)));
				const int vh = static_cast<int>(std::lround(std::fabs(h.dejudderExtras.dejudderGeometry.targetCrop.y1 - h.dejudderExtras.dejudderGeometry.targetCrop.y0)));
				if (w > 0 && vh > 0)
				{
					if (!h.dejudderExtras.dejudderNextVectorField)
						h.dejudderExtras.dejudderNextVectorField = std::make_unique<DejudderRendered::VectorField>(h.log, h.d3d11->gpu);
					const ::Dejudder::Settings matcher = RenderedWarpSettings(*h.dejudder, vh);
					const bool fromSnapshot = facts.engineField && field.fwd != nullptr && field.fwd != h.dejudder->Field();
					pl_tex warpField = (facts.engineField && field.fwd != nullptr) ? field.fwd : h.dejudder->Field();
					pl_tex warpTrust = (facts.engineField && field.trust != nullptr) ? field.trust : h.dejudder->FrameTrust();
					// Wave D (Pack #1 + BLKR-3): use indexed snapshot accessors via field.matcherSlot when serving
					// a snapshot slot (never alias slot 0 for other slots; sub/camera are legally optional nullptr).
					pl_tex warpSub = fromSnapshot
						? (field.matcherSlot >= 0 ? h.vectorEngine.SnapSubFieldAt(field.matcherSlot) : nullptr)
						: h.dejudder->SubField();
					pl_tex warpCamera = fromSnapshot
						? (field.matcherSlot >= 0 ? h.vectorEngine.SnapCameraAt(field.matcherSlot) : nullptr)
						: h.dejudder->Camera();
					float camHomography[9] = {};
					bool hasCamHomography = false;
					VpSkeleton::AcquireResult camLabelsPin;
					pl_tex camLabels = nullptr;
					float camWeight = 0.0f;
					if (h.host)
					{
						Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand();
						const Vpv::Skeleton::FrameMemo fm = demand ? demand->MemoFor(h.host, nextSourceSequence) : Vpv::Skeleton::FrameMemo();
						const int estW = (facts.engineField && field.gridW > 0) ? (field.gridW * field.blockSize)
							: (warpField ? warpField->params.w * 16 : h.dejudder->BlocksX() * 16);
						const int estH = (facts.engineField && field.gridH > 0) ? (field.gridH * field.blockSize)
							: (warpField ? warpField->params.h * 16 : h.dejudder->BlocksY() * 16);
						AcquireCameraHomographyAndLabels(h.host, fm.memo.get(), sourceSequence, nextSourceSequence,
							estW, estH, camHomography, hasCamHomography, camLabelsPin, camLabels, 1.0f, &camWeight, nullptr, nullptr);
					}
					const float* const nextWarpHomography = (hasCamHomography && camWeight > 0.0f && camLabels != nullptr)
						? camHomography : nullptr;
					const pl_tex nextWarpLabels = nextWarpHomography ? camLabels : nullptr;
					pl_tex next = nullptr;
					if (h.dejudderExtras.dejudderNextVectorField->Run(warpField, warpTrust, h.dejudder->GetSettings().minTrustedShare, 0.0f,
							h.dejudderExtras.dejudderGeometry, w, vh, next, warpSub, &matcher, warpCamera, true,
							nextWarpHomography, nextWarpLabels, camWeight) && next)
					{
						h.dejudderExtras.dejudderNextVectors = next;
						h.dejudderExtras.dejudderNextVectorsSequence = nextSourceSequence;
						h.dejudderExtras.dejudderNextVectorsFrom = sourceSequence;   // GEM-SD-VECTORS MUST-2: A, for the stamp check at B
						h.dejudderExtras.ditherNextGate.Bind(sourceSequence, nextSourceSequence, h.dejudderEstimatedEpoch);
						h.dejudderExtras.dejudderNextVectorsGeometry = h.dejudderExtras.dejudderGeometry;
						h.dejudderExtras.dejudderNextVectorsW = w;
						h.dejudderExtras.dejudderNextVectorsH = vh;
						mapped = true;
					}
				}
				else
					mapped = false;   // an empty destination: nothing to map (counted as MapFailed, as the own search covers B)
			}
			DV::Tracker& tracker = DV::Registry::ForHost(h.host);
			const unsigned long long nowMs = GetTickCount64();
			choice = tracker.Note(choice, mapped, nowMs);
			if (h.syncFallback)
				for (const FallbackCatalog::Decision& decision : tracker.Decisions(nowMs))
					h.syncFallback(decision);
			if (tracker.TakeChanged())
				DebugLog::Log("Sigma-delta vectors on the new frame's present: %s", tracker.StatusSegment().c_str());
		}

		void PrepareDejudderCamera(VpMotion::DejudderCameraState& bindings, const void* host, uint64_t sourceSequence, float phaseT)
		{
			// K9-3 (B4, default OFF): when camera_use_dejudder is enabled, evaluate P9 camera availability / phase weight
			// (strictest policy) for visible status and late fallback; off = zero work, byte-identical.
			if (!bindings.config.enabled)
				return;
			const auto* dir = static_cast<const CameraLink::ICameraLinkDirectory*>(
				Vpv::Hub::ExtensionHub::Instance().Query(CameraLink::kCameraDirectoryQueryId));
			const CameraLink::ICameraLink* camLink = dir ? dir->LinkFor(host) : nullptr;
			bindings.Prepare(camLink, sourceSequence, static_cast<double>(phaseT));
		}

		bool CameraUseDejudderEnabled(const void* host)
		{
			if (!host)
				return false;
			const auto* camExt = static_cast<const Vpv::Camera::CameraExtension*>(
				Vpv::Hub::ExtensionHub::Instance().Query(Vpv::Camera::CameraExtension::kQueryId));
			if (!camExt)
				return false;
			return camExt->CameraSettingsOf(host).Effective().Use().dejudder;
		}

		namespace
		{
			struct HostCameraBlendEntry
			{
				CameraModel::BlendState blend;
				uint64_t lastPairTo = 0;
				double lastWeight = 0.0;
			};

			std::mutex& HostCameraBlendMutex()
			{
				static std::mutex m;
				return m;
			}

			std::map<const void*, HostCameraBlendEntry>& HostCameraBlendMap()
			{
				static std::map<const void*, HostCameraBlendEntry> map;
				return map;
			}

			void ResetHostCameraBlend(const void* host)
			{
				if (!host)
					return;
				std::lock_guard<std::mutex> lock(HostCameraBlendMutex());
				HostCameraBlendMap().erase(host);
			}

			double StepHostCameraBlend(const void* host, uint64_t pairTo, const CameraModel::CameraMotion* rec)
			{
				if (!host)
					return 0.0;
				std::lock_guard<std::mutex> lock(HostCameraBlendMutex());
				HostCameraBlendEntry& entry = HostCameraBlendMap()[host];
				if (entry.lastPairTo == pairTo && pairTo != 0)
					return entry.lastWeight;
				if (pairTo < entry.lastPairTo)
					entry.blend.Reset();
				entry.lastPairTo = pairTo;
				entry.lastWeight = entry.blend.Update(CameraPhase::StrictPolicy(true), rec);
				return entry.lastWeight;
			}

			void DropHostCameraBlend(const void* host, uint64_t pairTo)
			{
				if (!host)
					return;
				std::lock_guard<std::mutex> lock(HostCameraBlendMutex());
				HostCameraBlendEntry& entry = HostCameraBlendMap()[host];
				entry.blend.Reset();
				entry.lastPairTo = pairTo;
				entry.lastWeight = 0.0;
			}

			bool Solve8x8(double a[8][8], double b[8], double x[8])
			{
				for (int c = 0; c < 8; ++c)
				{
					int piv = c;
					double best = std::fabs(a[c][c]);
					for (int r = c + 1; r < 8; ++r)
					{
						const double v = std::fabs(a[r][c]);
						if (v > best) { best = v; piv = r; }
					}
					if (!(best > 1e-12) || !std::isfinite(best))
						return false;
					if (piv != c)
					{
						for (int k = c; k < 8; ++k) std::swap(a[c][k], a[piv][k]);
						std::swap(b[c], b[piv]);
					}
					const double inv = 1.0 / a[c][c];
					for (int r = c + 1; r < 8; ++r)
					{
						const double f = a[r][c] * inv;
						for (int k = c; k < 8; ++k) a[r][k] -= f * a[c][k];
						b[r] -= f * b[c];
					}
				}
				for (int r = 7; r >= 0; --r)
				{
					double v = b[r];
					for (int k = r + 1; k < 8; ++k) v -= a[r][k] * x[k];
					x[r] = v / a[r][r];
					if (!std::isfinite(x[r]))
						return false;
				}
				return true;
			}

			bool CentredToPixelHomography(const double h[9], double cx, double cy, float out[9])
			{
				const double a0 = h[0], a1 = h[1], a2 = h[2] - h[0] * cx - h[1] * cy;
				const double b0 = h[3], b1 = h[4], b2 = h[5] - h[3] * cx - h[4] * cy;
				const double c0 = h[6], c1 = h[7], c2 = h[8] - h[6] * cx - h[7] * cy;
				const double pix[9] = {
					a0 + cx * c0, a1 + cx * c1, a2 + cx * c2,
					b0 + cy * c0, b1 + cy * c1, b2 + cy * c2,
					c0,           c1,           c2
				};
				for (int i = 0; i < 9; ++i)
				{
					out[i] = static_cast<float>(pix[i]);
					if (!std::isfinite(out[i]))
						return false;
				}
				return true;
			}
		}

		bool EvaluateCameraHomographyAtPhase(const CameraModel::Params& params, const CameraModel::Rect& picture, float phase, float homographyOut[9])
		{
			if (!homographyOut || picture.Empty() || params.type == CameraModel::ModelType::None)
				return false;
			const double tEval = (std::isfinite(phase) && std::fabs(phase) > 1e-6f) ? static_cast<double>(phase) : 1.0;
			const CameraPhase::PhaseField pf = CameraPhase::AtPhase(params, picture, tEval);
			if (!pf.Ok())
				return false;
			const double cx = picture.CentreX(), cy = picture.CentreY();
			const double invT = 1.0 / tEval;
			if (params.type != CameraModel::ModelType::Homography && params.type != CameraModel::ModelType::Rotation3D)
			{
				// Translation / Similarity / Affine: AtPhase displacement is strictly affine in picture-centred (x, y),
				// so dividing by tEval reproduces CameraPhase::AtPhase(params, picture, phase) exactly when the shader
				// multiplies displacement by phase (preserving log-scale and shortest-arc rotation with zero shrinkage).
				double dx0 = 0.0, dy0 = 0.0, dx1 = 0.0, dy1 = 0.0, dx2 = 0.0, dy2 = 0.0;
				pf.Displacement(0.0, 0.0, dx0, dy0);
				pf.Displacement(1.0, 0.0, dx1, dy1);
				pf.Displacement(0.0, 1.0, dx2, dy2);
				const double h[9] = {
					1.0 + (dx1 - dx0) * invT, (dx2 - dx0) * invT,       dx0 * invT,
					(dy1 - dy0) * invT,       1.0 + (dy2 - dy0) * invT, dy0 * invT,
					0.0,                      0.0,                      1.0
				};
				return CentredToPixelHomography(h, cx, cy, homographyOut);
			}
			// Projective homography: at t == 1 (or t == 0 fallback) use validated params directly; at intermediate phases
			// fit the exact 4-corner projective homography matching x + AtPhase(x) / tEval, falling back to Similarity
			// if any corner approaches the horizon.
			if (std::fabs(tEval - 1.0) <= 1e-6)
				return CentredToPixelHomography(params.h, cx, cy, homographyOut);
			const double hw = 0.5 * picture.Width(), hh = 0.5 * picture.Height();
			const double sx[4] = { -hw, hw, hw, -hw };
			const double sy[4] = { -hh, -hh, hh, hh };
			double A[8][8] = {}, B[8] = {}, sol[8] = {};
			for (int k = 0; k < 4; ++k)
			{
				double dx = 0.0, dy = 0.0;
				pf.Displacement(sx[k], sy[k], dx, dy);
				const double ux = sx[k] + dx * invT;
				const double uy = sy[k] + dy * invT;
				const int r0 = 2 * k, r1 = 2 * k + 1;
				A[r0][0] = sx[k]; A[r0][1] = sy[k]; A[r0][2] = 1.0; A[r0][6] = -ux * sx[k]; A[r0][7] = -ux * sy[k]; B[r0] = ux;
				A[r1][3] = sx[k]; A[r1][4] = sy[k]; A[r1][5] = 1.0; A[r1][6] = -uy * sx[k]; A[r1][7] = -uy * sy[k]; B[r1] = uy;
			}
			if (Solve8x8(A, B, sol))
			{
				const double h[9] = { sol[0], sol[1], sol[2], sol[3], sol[4], sol[5], sol[6], sol[7], 1.0 };
				bool probesSafe = true;
				const double px[5] = { -hw, hw, hw, -hw, 0.0 }, py[5] = { -hh, -hh, hh, hh, 0.0 };
				for (int i = 0; i < 5 && probesSafe; ++i)
					if (!(h[6] * px[i] + h[7] * py[i] + h[8] > 1e-6))
						probesSafe = false;
				if (probesSafe && CentredToPixelHomography(h, cx, cy, homographyOut))
					return true;
			}
			// Safe similarity fallback from pf.Similarity() (always horizon-free and finite).
			const CameraPhase::Sim& sim = pf.Similarity();
			const double e = std::exp(sim.logScale), ca = e * std::cos(sim.angle), sa = e * std::sin(sim.angle);
			const double hSim[9] = {
				1.0 + (ca - 1.0) * invT, -sa * invT,              sim.tx * invT,
				sa * invT,               1.0 + (ca - 1.0) * invT, sim.ty * invT,
				0.0,                     0.0,                     1.0
			};
			return CentredToPixelHomography(hSim, cx, cy, homographyOut);
		}

		void ResetCameraBlend(const void* host)
		{
			ResetHostCameraBlend(host);
		}

		void SyncDejudderCameraSettings(VpMotion::DejudderCameraState& bindings, const void* host, bool originalPathway)
		{
			const bool enable = !originalPathway && CameraUseDejudderEnabled(host);
			if (bindings.config.enabled != enable)
			{
				bindings.config.enabled = enable;
				if (!enable)
				{
					bindings.Reset();
					ResetHostCameraBlend(host);
				}
			}
			else if (!enable)
			{
				ResetHostCameraBlend(host);
			}
		}

		void AcquireCameraHomographyAndLabels(const void* host, VpSkeleton::SkeletonMemo* memo, uint64_t pairFrom, uint64_t pairTo,
			int estW, int estH, float homographyOut[9], bool& hasHomography,
			VpSkeleton::AcquireResult& labelsPinOut, pl_tex& labelsOut,
			float phase, float* cameraWeightOut, CameraModel::Params* activeParamsOut, CameraModel::Rect* pictureOut)
		{
			hasHomography = false;
			labelsOut = nullptr;
			labelsPinOut = VpSkeleton::AcquireResult();
			if (cameraWeightOut)
				*cameraWeightOut = 0.0f;
			if (activeParamsOut)
				*activeParamsOut = CameraModel::Params();
			if (pictureOut)
				*pictureOut = CameraModel::Rect();
			if (!CameraUseDejudderEnabled(host) || !memo || pairTo == 0 || estW <= 0 || estH <= 0)
			{
				if (host && !CameraUseDejudderEnabled(host))
					ResetHostCameraBlend(host);
				return;
			}
			CameraModel::CameraMotion rec;
			bool decoded = false;
			auto pairMatches = [pairFrom, pairTo](const CameraModel::CameraMotion& m) {
				return (m.pairFrom == 0 && m.pairTo == 0 && m.seq == pairTo) ||
					(m.pairFrom == pairFrom && m.pairTo == pairTo);
			};
			VpSkeleton::AcquireResult cam = memo->TryReadPublishedCpu(VpSkeleton::kP9CameraSmoothed, pairTo);
			if (!cam.Ok() &&
				!memo->Released(pairTo) &&
				!memo->AheadOfSeal(pairTo) &&
				memo->HasOwnerFill(VpSkeleton::kP9CameraSmoothed, VpSkeleton::AcquireForm::Cpu))
			{
				cam = memo->Acquire(VpSkeleton::kP9CameraSmoothed, pairTo, VpSkeleton::AcquireForm::Cpu);
			}
			if (cam.Ok() && cam.cpu && cam.cpuBytes > 0 &&
				CameraLink::DecodeSmoothedPod(cam.cpu, cam.cpuBytes, rec) &&
				pairMatches(rec))
			{
				decoded = true;
			}
			else
			{
				VpSkeleton::AcquireResult p7 = memo->TryReadPublishedCpu(VpSkeleton::kP7CameraFit, pairTo);
				if (!p7.Ok() &&
					!memo->Released(pairTo) &&
					!memo->AheadOfSeal(pairTo) &&
					memo->HasOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu))
				{
					p7 = memo->Acquire(VpSkeleton::kP7CameraFit, pairTo, VpSkeleton::AcquireForm::Cpu);
				}
				if (p7.Ok() && p7.cpu && p7.cpuBytes > 0 &&
					CameraLink::DecodeRecordPod(p7.cpu, p7.cpuBytes, rec, /*withBlocks=*/false) &&
					pairMatches(rec))
				{
					decoded = true;
				}
			}
			// D3 #7: route through CameraPhase::StrictPolicy + per-host BlendState (threshold 0.85, floor 0.70,
			// blendWidth 0.05, rateLimit 0.20) so low-confidence / missing / unusable records never jump to weight 1.0.
			const double w = StepHostCameraBlend(host, pairTo, decoded ? &rec : nullptr);
			if (decoded && rec.valid && CameraModel::ReasonUsable(rec.reason) && w > 0.0)
			{
				const CameraModel::Params& p = (rec.smoothed && rec.smoothedParams.type != CameraModel::ModelType::None)
					? rec.smoothedParams : rec.params;
				CameraModel::Rect pic = rec.picture;
				if (pic.Empty())
				{
					pic.left = 0.0;
					pic.top = 0.0;
					pic.right = static_cast<double>(estW);
					pic.bottom = static_cast<double>(estH);
				}
				if (p.type != CameraModel::ModelType::None && EvaluateCameraHomographyAtPhase(p, pic, phase, homographyOut))
				{
					hasHomography = true;
					if (cameraWeightOut)
						*cameraWeightOut = static_cast<float>(w);
					if (activeParamsOut)
						*activeParamsOut = p;
					if (pictureOut)
						*pictureOut = pic;
				}
				else
				{
					// Degenerate / horizon-crossing model: refuse visibly and reset BlendState immediately.
					DropHostCameraBlend(host, pairTo);
				}
			}
			VpSkeleton::AcquireResult lbl =
				((memo->HasOwnerFill(VpSkeleton::kP8CameraLabels, VpSkeleton::AcquireForm::Gpu) || memo->HasLaneSource())
					&& memo->IsAdmittedSeq(pairTo))
					? memo->Acquire(VpSkeleton::kP8CameraLabels, pairTo, VpSkeleton::AcquireForm::Gpu)
					: memo->TryReadPublishedGpu(VpSkeleton::kP8CameraLabels, pairTo);
			if (lbl.Ok() && lbl.gpu.resource != nullptr)
			{
				labelsOut = static_cast<pl_tex>(lbl.gpu.resource);
				labelsPinOut = std::move(lbl);
			}
		}

		void AppendDejudderStatusExtras(std::string& text, bool pulldown, uint32_t pulldownCadence, double pulldownFilmHz,
			unsigned long long pulldownSkipped, bool occlusionMask, uint64_t maskUsedTick, uint64_t now,
			const std::string& maskState, const VpMotion::DejudderCameraState& cameraBindings)
		{
			if (pulldown)
			{
				char buf[128];
				const int cycle = static_cast<int>(pulldownCadence >> 16), unique = static_cast<int>(pulldownCadence & 0xffffu);
				if (pulldownCadence != 0 && unique > 0 && pulldownFilmHz > 0.0)
					std::snprintf(buf, sizeof(buf), ", pulldown %s, %llu repeats skipped",
						Pulldown::Describe(pulldownFilmHz, pulldownFilmHz * cycle / unique, unique, cycle).c_str(),
						pulldownSkipped);
				else
					std::snprintf(buf, sizeof(buf), ", pulldown: none found");
				text += buf;
			}
			// "mask on" only when the mask was used within the last second.
			if (occlusionMask)
				text += maskUsedTick != 0 && now - maskUsedTick < 1000 ? std::string(", mask on") :
					", " + (maskState.empty() ? std::string("mask waiting") : maskState);
			// K9-3 (B4, default OFF): visible camera P9 weight / causal / late fallback suffix (empty when off).
			if (cameraBindings.config.enabled)
				text += cameraBindings.StatusSuffix();
		}

		bool RunFrameInterpolationWithMemo(Interpolator::FrameInterpolator& frameInterpolator,
			const ::Dejudder::Planes& a, const ::Dejudder::Planes& b, const Interpolator::Motion& motion,
			float t, InterpolationPolicy::Fallback fallbackMode, ::Dejudder::Planes& out,
			VpSkeleton::SkeletonMemo* memo, uint64_t seqA, uint64_t seqB,
			const std::function<void(const FallbackCatalog::Decision&)>& syncFallback)
		{
			const bool ran = frameInterpolator.Run(a, b, motion, t, fallbackMode, out, 0, 0, memo, seqA, seqB);
			if (syncFallback)
			{
				const std::string& bmWhy = frameInterpolator.LastBandMemoFallback();
				syncFallback(bmWhy.empty()
					? FallbackCatalog::Released("product.interpolator")
					: FallbackCatalog::ProductFallback("product.interpolator", bmWhy));
			}
			return ran;
		}

		void PopulateInterpolatorFastObjects(const FastObjects::FastObjectTrackSet* tracks, float phaseT, Interpolator::Motion& motion,
			uint64_t expectedFrameIndex, float cropOriginX, float cropOriginY)
		{
			motion.fastObjectCount = 0;
			if (tracks == nullptr || !tracks->hasFrame || tracks->count == 0u)
				return;
			if (expectedFrameIndex != 0u && tracks->frameIndex != expectedFrameIndex)
				return;
			const float offX = std::isfinite(cropOriginX) ? cropOriginX : 0.0f;
			const float offY = std::isfinite(cropOriginY) ? cropOriginY : 0.0f;
			const uint32_t n = (std::min)(tracks->count, FastObjects::kMaxTracksHardCap);   // VPV-FALLBACK none: array bound (count never exceeds fixed capacity)
			int picked[Interpolator::Motion::kMaxFastObjects];
			int pickedCount = 0;
			for (uint32_t i = 0; i < n; ++i)
			{
				const FastObjects::FastObjectTrack& trk = tracks->tracks[i];
				// Audit H1: strictly honour IsMeasuredValid — NEVER inject Predicted, Uncertain, Coasting, or Clutter vectors.
				if (!FastObjects::IsMeasuredValid(trk))
					continue;
				if (!std::isfinite(trk.confidence) || !std::isfinite(trk.radiusPx))
					continue;
				if (pickedCount < Interpolator::Motion::kMaxFastObjects)
				{
					picked[pickedCount++] = static_cast<int>(i);
				}
				else
				{
					int worst = 0;
					for (int k = 1; k < pickedCount; ++k)
						if (tracks->tracks[picked[k]].confidence < tracks->tracks[picked[worst]].confidence)
							worst = k;
					if (trk.confidence > tracks->tracks[picked[worst]].confidence)
						picked[worst] = static_cast<int>(i);
				}
			}
			std::sort(picked, picked + pickedCount, [&](int a, int b) {
				return tracks->tracks[a].confidence != tracks->tracks[b].confidence
					? tracks->tracks[a].confidence > tracks->tracks[b].confidence : a < b;
			});
			for (int k = 0; k < pickedCount; ++k)
			{
				const FastObjects::FastObjectTrack& trk = tracks->tracks[picked[k]];
				float px = 0.0f, py = 0.0f;
				FastObjects::EvaluateTrackPosition(trk, phaseT, px, py);
				if (!std::isfinite(px) || !std::isfinite(py) || !std::isfinite(trk.cx) || !std::isfinite(trk.cy) ||
					!std::isfinite(trk.vx) || !std::isfinite(trk.vy) || !std::isfinite(trk.radiusPx) || !(trk.radiusPx >= 0.0f))
					continue;
				Interpolator::Motion::FastObjectRegion dst{};
				dst.radiusPx = (std::max)(trk.radiusPx, 1.0f);
				dst.posX = px - offX;
				dst.posY = py - offY;
				dst.p0X = trk.cx - offX;
				dst.p0Y = trk.cy - offY;
				dst.p1X = (trk.cx + trk.vx) - offX;
				dst.p1Y = (trk.cy + trk.vy) - offY;
				dst.toPrevX = dst.p0X - dst.posX;
				dst.toPrevY = dst.p0Y - dst.posY;
				dst.toNextX = dst.p1X - dst.posX;
				dst.toNextY = dst.p1Y - dst.posY;
				const float capRad = (std::isfinite(trk.disocclusionCapsule.radiusPx) && trk.disocclusionCapsule.radiusPx > 0.0f)
					? trk.disocclusionCapsule.radiusPx : dst.radiusPx;
				dst.capRadiusPx = (std::max)(capRad, dst.radiusPx);

				const bool twoLeg = (trk.type == FastObjects::TrajectoryType::Impulse && trk.hasImpulse &&
					trk.impulseTau > 1e-4f && trk.impulseTau < 1.0f - 1e-4f &&
					std::isfinite(trk.impulseX) && std::isfinite(trk.impulseY));
				if (twoLeg)
				{
					dst.hasImpulse = true;
					dst.impulseX = trk.impulseX - offX;
					dst.impulseY = trk.impulseY - offY;
				}

				const bool hasValidNextStreak = trk.hasNextStreak &&
					std::isfinite(trk.nextStreakLenPx) && trk.nextStreakLenPx > dst.radiusPx &&
					std::isfinite(trk.nextStreakAngleRad);
				if (hasValidNextStreak)
				{
					const float halfChord1 = 0.5f * trk.nextStreakLenPx;
					dst.halfAxisEnd1X = halfChord1 * std::cos(trk.nextStreakAngleRad);
					dst.halfAxisEnd1Y = halfChord1 * std::sin(trk.nextStreakAngleRad);
					dst.hasEnd1Axis = true;
				}

				if (std::isfinite(trk.streakLenPx) && trk.streakLenPx > dst.radiusPx && std::isfinite(trk.streakAngleRad))
				{
					const float halfChord = 0.5f * trk.streakLenPx;
					dst.halfAxisEndX = halfChord * std::cos(trk.streakAngleRad);
					dst.halfAxisEndY = halfChord * std::sin(trk.streakAngleRad);

					if (!dst.hasEnd1Axis && twoLeg)
					{
						const float postDx = dst.p1X - dst.impulseX;
						const float postDy = dst.p1Y - dst.impulseY;
						const float postLen = std::hypot(postDx, postDy);
						if (std::isfinite(postLen) && postLen > 1e-4f)
						{
							dst.halfAxisEnd1X = halfChord * (postDx / postLen);
							dst.halfAxisEnd1Y = halfChord * (postDy / postLen);
							dst.hasEnd1Axis = true;
						}
					}

					const bool curvedOrBounce = twoLeg ||
						trk.type == FastObjects::TrajectoryType::Ballistic ||
						(std::isfinite(trk.ax) && std::fabs(trk.ax) > 1e-6f) ||
						(std::isfinite(trk.ay) && std::fabs(trk.ay) > 1e-6f);
					if (!dst.hasEnd1Axis && curvedOrBounce)
					{
						const float epsEnd = 1e-2f;
						float xm1 = 0.0f, ym1 = 0.0f, xp1 = 0.0f, yp1 = 0.0f;
						FastObjects::EvaluateTrackPosition(trk, 1.0f - epsEnd, xm1, ym1);
						FastObjects::EvaluateTrackPosition(trk, 1.0f, xp1, yp1);
						const float tx1 = xp1 - xm1;
						const float ty1 = yp1 - ym1;
						const float tLen1 = std::hypot(tx1, ty1);
						if (std::isfinite(tLen1) && tLen1 > 1e-4f)
						{
							dst.halfAxisEnd1X = halfChord * (tx1 / tLen1);
							dst.halfAxisEnd1Y = halfChord * (ty1 / tLen1);
							dst.hasEnd1Axis = true;
						}
					}
					if (twoLeg && phaseT > trk.impulseTau && hasValidNextStreak)
					{
						dst.halfAxisAlphaX = dst.halfAxisEnd1X;
						dst.halfAxisAlphaY = dst.halfAxisEnd1Y;
					}
					else if (curvedOrBounce)
					{
						// Evaluate instantaneous trajectory tangent at phaseT so curved/post-bounce shutter capsules rotate smoothly.
						const float eps = 1e-2f;
						const float clampedT = (std::max)(0.0f, (std::min)(1.0f, phaseT));
						float tMinus = (std::max)(0.0f, clampedT - eps);
						float tPlus = (std::min)(1.0f, clampedT + eps);
						if (twoLeg)
						{
							if (clampedT <= trk.impulseTau)
							{
								tPlus = (std::min)(trk.impulseTau, clampedT + eps);
								tMinus = (std::max)(0.0f, tPlus - eps);
							}
							else
							{
								tMinus = (std::max)(trk.impulseTau, clampedT - eps);
								tPlus = (std::min)(1.0f, tMinus + eps);
							}
						}
						float xm = 0.0f, ym = 0.0f, xp = 0.0f, yp = 0.0f;
						FastObjects::EvaluateTrackPosition(trk, tMinus, xm, ym);
						FastObjects::EvaluateTrackPosition(trk, tPlus, xp, yp);
						const float tx = xp - xm;
						const float ty = yp - ym;
						const float tLen = std::hypot(tx, ty);
						if (tLen > 1e-4f)
						{
							dst.halfAxisAlphaX = halfChord * (tx / tLen);
							dst.halfAxisAlphaY = halfChord * (ty / tLen);
						}
						else
						{
							dst.halfAxisAlphaX = dst.halfAxisEndX;
							dst.halfAxisAlphaY = dst.halfAxisEndY;
						}
					}
					else
					{
						dst.halfAxisAlphaX = dst.halfAxisEndX;
						dst.halfAxisAlphaY = dst.halfAxisEndY;
					}
				}
				else if (twoLeg && phaseT > trk.impulseTau && hasValidNextStreak)
				{
					dst.halfAxisAlphaX = dst.halfAxisEnd1X;
					dst.halfAxisAlphaY = dst.halfAxisEnd1Y;
				}
				motion.fastObjects[motion.fastObjectCount++] = dst;
			}
		}

		bool RunVpPhaseInterpolationHost(const void* host, std::unique_ptr<Interpolator::FrameInterpolator>& frameInterpolator,
			pl_log log, pl_gpu gpu, const VpvRenderer::Fields& activeSettings,
			const ::Dejudder::Planes& a, const ::Dejudder::Planes& b, const Interpolator::Motion& motion,
			float t, ::Dejudder::Planes& out, VpMotion::VectorEngine& vectorEngine,
			Dejudder::ExtrasState& dejudderExtras, uint64_t nowTickMs,
			const std::function<void(const FallbackCatalog::Decision&)>& syncFallback,
			const FastObjects::FastObjectTrackSet* fastObjects)
		{
			if (!frameInterpolator)
				frameInterpolator = std::make_unique<Interpolator::FrameInterpolator>(log, gpu);
			frameInterpolator->SetGrain(activeSettings.interpolationGrain);
			const std::shared_ptr<VpSkeleton::SkeletonMemo> memo = vectorEngine.SkeletonMemoFor(dejudderExtras.vpPhaseSeqA);
			Interpolator::Motion localMotion = motion;
			PopulateInterpolatorFastObjects(fastObjects, t, localMotion, dejudderExtras.vpPhaseSeqA);
			VpSkeleton::AcquireResult labelsPin;
			const int estW = a.luma ? a.luma->params.w : (localMotion.field ? localMotion.field->params.w * 16 : 0);
			const int estH = a.luma ? a.luma->params.h : (localMotion.field ? localMotion.field->params.h * 16 : 0);
			AcquireCameraHomographyAndLabels(host, memo.get(), dejudderExtras.vpPhaseSeqA, dejudderExtras.vpPhaseSeqB,
				estW, estH, localMotion.homography, localMotion.hasHomography, labelsPin, localMotion.cameraLabels,
				t, &localMotion.cameraWeight);
			const bool ran = RunFrameInterpolationWithMemo(*frameInterpolator, a, b, localMotion, t,
				activeSettings.interpolationFallback, out, memo.get(), dejudderExtras.vpPhaseSeqA, dejudderExtras.vpPhaseSeqB,
				syncFallback);
			if (syncFallback)
				syncFallback(dejudderExtras.motionConsumerFailures.Note(nowTickMs, ran ? nullptr : "interpolation failed"));
			if (!ran)
			{
				if (++dejudderExtras.interpolationFailures == 1 || dejudderExtras.interpolationFailures % 2400 == 0)
					DebugLog::Log("Interpolation: failed (%s; %llu failures); the source frame is shown",
						frameInterpolator->LastError().c_str(), dejudderExtras.interpolationFailures);
				return false;
			}
			return true;
		}

		bool RunEntranceOncePhaseInterpolationHost(const void* host, std::unique_ptr<Interpolator::FrameInterpolator>& frameInterpolator,
			pl_log log, pl_gpu gpu, const VpvRenderer::Fields& activeSettings,
			const ::Dejudder::Planes& a, const ::Dejudder::Planes& b, const Interpolator::Motion& motion,
			float t, ::Dejudder::Planes& out, int estW, int estH, VpMotion::VectorEngine& vectorEngine,
			uint64_t seqA, uint64_t seqB,
			const FastObjects::FastObjectTrackSet* fastObjects,
			float cropOriginX, float cropOriginY)
		{
			if (!frameInterpolator)
				frameInterpolator = std::make_unique<Interpolator::FrameInterpolator>(log, gpu);
			frameInterpolator->SetGrain(activeSettings.interpolationGrain);
			Interpolator::Motion localMotion = motion;
			PopulateInterpolatorFastObjects(fastObjects, t, localMotion, seqA, cropOriginX, cropOriginY);
			VpSkeleton::AcquireResult labelsPin;
			const std::shared_ptr<VpSkeleton::SkeletonMemo> memo = vectorEngine.SkeletonMemoFor(seqA);
			AcquireCameraHomographyAndLabels(host, memo.get(), seqA, seqB,
				estW, estH, localMotion.homography, localMotion.hasHomography, labelsPin, localMotion.cameraLabels,
				t, &localMotion.cameraWeight);
			return frameInterpolator->Run(a, b, localMotion, t, activeSettings.interpolationFallback, out, estW, estH);
		}

		void SyncEstimatorFallbacks(const ::Dejudder::MotionWarp& dejudder,
			const std::function<void(const FallbackCatalog::Decision&)>& syncFallback)
		{
			if (!syncFallback)
				return;
			syncFallback(dejudder.LastPairGlobalFallback());
			// POD1-M7: surface U7 scene-verdict fallback visibly in the host FallbackStatus registry.
			const std::string& u7Why = dejudder.LastU7SceneFallback();
			syncFallback(u7Why.empty()
				? FallbackCatalog::Released("motion.u7_scene")
				: FallbackCatalog::Engaged("motion.u7_scene", u7Why));
		}

		void LogDebugPhaseAb(pl_gpu gpu, pl_dispatch dispatch, pl_tex aLuma, pl_tex bLuma, pl_tex motionField,
			uint64_t sourceSequence, uint64_t nextSourceSequence, double vpOutputPhase, bool vectors)
		{
			if (!gpu || !dispatch || !aLuma || !bLuma ||
				aLuma->params.w != bLuma->params.w || aLuma->params.h != bLuma->params.h)
				return;
			auto readBack = [&](pl_tex src, std::vector<uint8_t>& out) {
				pl_tex_params tp{};
				tp.w = src->params.w; tp.h = src->params.h; tp.format = src->params.format;
				if (src->params.format->type == PL_FMT_FLOAT)
					tp.format = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
						static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				if (!tp.format) return false;
				tp.sampleable = true; tp.renderable = true; tp.host_readable = true;
				pl_tex copy = pl_tex_create(gpu, &tp);
				if (!copy) return false;
				pl_shader sh = pl_dispatch_begin(dispatch);
				pl_sample_src sample{};
				sample.tex = src;
				sample.components = src->params.format->num_components;
				bool ok = pl_shader_sample_direct(sh, &sample);
				if (ok)
				{
					pl_dispatch_params dp{};
					dp.shader = &sh;
					dp.target = copy;
					ok = pl_dispatch_finish(dispatch, &dp);
				}
				else
					pl_dispatch_abort(dispatch, &sh);
				if (ok)
				{
					out.resize(static_cast<size_t>(tp.w) * tp.h * tp.format->texel_size);
					pl_tex_transfer_params t{};
					t.tex = copy;
					t.ptr = out.data();
					ok = pl_tex_download(gpu, &t);
				}
				pl_tex_destroy(gpu, &copy);
				return ok;
			};
			std::vector<uint8_t> da, db;
			size_t differing = 0;
			const bool ok = readBack(aLuma, da) && readBack(bLuma, db) && da.size() == db.size();
			if (ok)
				for (size_t i = 0; i < da.size(); ++i) differing += da[i] != db[i] ? 1 : 0;
			double meanLen = 0.0, maxLen = 0.0, gx = 0.0, gy = 0.0;
			size_t trusted = 0, blocks = 0;
			if (motionField)
			{
				std::vector<uint8_t> df;
				if (readBack(motionField, df) && df.size() == static_cast<size_t>(motionField->params.w) * motionField->params.h * 16)
				{
					const float* f = reinterpret_cast<const float*>(df.data());
					blocks = df.size() / 16;
					for (size_t i = 0; i < blocks; ++i)
						if (f[i * 4 + 2] > 0.5f)
						{
							const double l = std::sqrt(double(f[i * 4]) * f[i * 4] + double(f[i * 4 + 1]) * f[i * 4 + 1]);
							meanLen += l; maxLen = (std::max)(maxLen, l); gx += f[i * 4]; gy += f[i * 4 + 1]; ++trusted;
						}
					if (trusted) { meanLen /= trusted; gx /= trusted; gy /= trusted; }
				}
			}
			DebugLog::Log("DEBUG phase A/B: sequence %llu next %llu phase %.3f vectors %d: luma bytes differing %zu of %zu%s; field: %zu of %zu blocks trusted, |v| mean %.3f max %.3f, mean v (%.3f, %.3f)",
				static_cast<unsigned long long>(sourceSequence), static_cast<unsigned long long>(nextSourceSequence),
				vpOutputPhase, vectors ? 1 : 0, differing, da.size(), ok ? "" : " (readback failed)", trusted, blocks, meanLen, maxLen, gx, gy);
		}

		std::string FormatDejudderStatus(const DejudderStatusHost& h)
		{
			std::string text;
			const bool on = h.activeSettings.dejudderStrength > 0.0 || h.activeSettings.dejudderStrengthEven > 0.0 ||
				h.activeSettings.occlusionMask || h.activeSettings.interpolation != InterpolationPolicy::Mode::Off;
			if (on)
			{
				char line[260];
				const Vpv::Dejudder::DejudderExtraStats& st = h.dejudderExtras.dejudderExtraStats;
				char dither[64] = "";
				if (st.ditherMsExternal > 0.0 || st.ditherMsOwn > 0.0)
					std::snprintf(dither, sizeof(dither), ", dither %.2f ms (%s)",
						st.ditherLastExternal ? st.ditherMsExternal : st.ditherMsOwn,
						st.ditherLastExternal ? "de-judder vectors" : "own search");
				if (h.activeSettings.interpolation != InterpolationPolicy::Mode::Off && !h.interpolating &&
					h.dejudderReason != DejudderPolicy::Reason::Active)
					std::snprintf(line, sizeof(line), "interpolation: %s", InterpolationPolicy::Name(h.interpReason));
				else if (h.dejudderReason != DejudderPolicy::Reason::Active)
					std::snprintf(line, sizeof(line), "%s", DejudderPolicy::Name(h.dejudderReason));
				else if (h.interpolating && h.vpTimelineActive)
					std::snprintf(line, sizeof(line), "interpolating per refresh (%s), ratio %.3f, %llu pictures, %llu held, %llu frames skipped, "
						"%llu gap pairs, %llu restarts", InterpolationPolicy::Name(h.activeSettings.interpolationFallback),
						h.interpRatio, h.vpPhasePictures, h.vpHeldPictures, h.vpSkippedFrames, h.vpGapPairs, h.vpTimelineRestarts);
				else if (h.interpolating)
					std::snprintf(line, sizeof(line), "interpolating (%s), ratio %.3f, +%d pictures %.1f ms, late %llu, full %llu, held %llu%s",
						InterpolationPolicy::Name(h.activeSettings.interpolationFallback), st.cadenceRatio, st.lastExtrasPerFrame,
						st.lastMs, st.late + st.nextFrameLate, st.swapchainFull, st.holds, dither);
				else if (!h.dejudderExtrasAllowed)
					std::snprintf(line, sizeof(line), "mask only (cadence %.2f)", st.cadenceRatio);
				else
					std::snprintf(line, sizeof(line), "s=%.2f, cadence %.2f, +%d extras %.1f ms, late %llu, full %llu, held %llu%s",
						h.activeSettings.dejudderStrength, st.cadenceRatio, st.lastExtrasPerFrame, st.lastMs,
						st.late + st.nextFrameLate, st.swapchainFull, st.holds, dither);
				text = line;
				if (h.activeSettings.dejudderEstimateAhead && h.dejudderAhead.Hits() + h.dejudderAhead.Sequential() > 0)
				{
					char ahead[128];
					std::snprintf(ahead, sizeof(ahead), ", ahead %.0f%%%s%s", 100.0 * static_cast<double>(h.dejudderAhead.Hits()) /
						static_cast<double>(h.dejudderAhead.Hits() + h.dejudderAhead.Sequential()),
						h.dejudderAhead.LastReason() != ::Dejudder::AheadSchedule::Reason::Ahead ? " (last: " : "",
						h.dejudderAhead.LastReason() != ::Dejudder::AheadSchedule::Reason::Ahead ?
							(std::string(::Dejudder::AheadSchedule::Name(h.dejudderAhead.LastReason())) + ")").c_str() : "");
					text += ahead;
				}
				if (h.renderAheadActive && h.raFrames > 0)
				{
					char ahead[160];
					std::snprintf(ahead, sizeof(ahead), ", render-ahead lead %.1f ms, late %llu, dropped %llu, gate level %d",
						h.raLead * 1000.0, h.raLate, h.raDropped, h.raGateLevel);
					text += ahead;
				}
				if (h.dejudderExtras.ditherVectorsNextUsed > 0)
				{
					char next[64];
					std::snprintf(next, sizeof(next), ", dither new-frame vectors %llu",
						static_cast<unsigned long long>(h.dejudderExtras.ditherVectorsNextUsed));
					text += next;
				}
				AppendDejudderStatusExtras(text, h.activeSettings.dejudderPulldown, h.pulldownCadence, h.pulldownFilmHz,
					h.pulldownSkipped, h.activeSettings.occlusionMask, h.maskUsedTick, h.now, h.maskState, h.cameraBindings);
				if (!h.motionSourceLogged.empty())
					text += ", motion: " + h.motionSourceLogged;
				const std::string onDemandSegment = h.vectorEngine.OnDemandStatusSegment();
				if (!onDemandSegment.empty())
					text += ", " + onDemandSegment;
			}
			if (h.activeSettings.vectorDemand)
			{
				const std::string vectorLine = VectorDemand::StatusLine(h.vectorDemand);
				if (!vectorLine.empty())
					text += (text.empty() ? std::string() : std::string("; ")) + vectorLine;
			}
			else
			{
				if (!h.activeSettings.pipelineOriginalPathway && h.motionVectorsRun)
				{
					const std::string offLine = VectorDemand::OffLine(h.vectorDemand);
					if (!offLine.empty())
						text += (text.empty() ? std::string() : std::string("; ")) + offLine;
				}
				if (!h.activeSettings.engineOffForced.empty())
					text += (text.empty() ? std::string() : std::string("; ")) + h.activeSettings.engineOffForced;
			}
			const std::string producerSegment = h.vectorEngine.ProducerStatusSegment();
			if (!producerSegment.empty())
				text += (text.empty() ? std::string() : std::string("; ")) + producerSegment;
			const std::string p3AheadLine = h.vectorEngine.P3AheadStatusLine();   // CFA-3B: the post-present slot's P3, never log-only
			if (!p3AheadLine.empty())
				text += (text.empty() ? std::string() : std::string("; ")) + p3AheadLine;
			return text;
		}
	}
}
