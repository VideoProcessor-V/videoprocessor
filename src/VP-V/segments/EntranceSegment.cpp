// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "EntranceSegment.h"
#include <VP-V/core/Ramp.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>

#include <VP-V/core/EntranceEpoch.h>
#include <VP-V/modules/control/diagnostics/DiagnosticOverrides.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/scaling/rebase/RebaseOwnerFills.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/GpuAttributionPl.h>
#include <VP-V/core/Products.h>
#include <VP-V/modules/input/source_analysis/focus_map/FocusMap.h>
#include <VP-V/modules/input/source_analysis/identity/SourceGeometryView.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdProduct.h>
#include <VP-V/modules/input/source_analysis/regions/EdgeMapFill.h>
#include <VP-V/modules/motion/estimation/P3FieldFill.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/grain_split/P10gFacts.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>
#include <VP-V/modules/scaling/output/EdgeMapStageOrdinal.h>
#include <VP-V/modules/scaling/route_4k/Route4k.h>
#include <VP-V/modules/repair/encoding/chroma/ChromaRepairModule.h>
#include <VP-V/modules/repair/encoding/chroma/PlayerUpsampleUndoGpu.h>
#include <VP-V/modules/scaling/chroma_upscale/SteadyChromaGpu.h>
#include <VP-V/modules/scaling/chroma_upscale/basic/BasicChromaGpu.h>

#include <VP-V/modules/control/diagnostics/DiagnosticsAdapter.h>
#include <DebugLog.h>
#include <VP-V/core/lib/GeneralRateLog.h>

#include <libplacebo/shaders/sampling.h>

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

// Commit 1 of S1 (see EntranceSegment.h): the renderer host's entrance code moved here verbatim.
// Names are kept (RunEntrance -> RunStages, RunMainEntrance -> RunMain, EntranceRebase -> Rebase,
// ...) so a reviewer can compare it line by line with the host before the extraction
// (feat/m2-entrance base 2f75d36d, LibplaceboVideoRenderer.cpp ~5597-6575). `host.Gpu()` stands
// for d3d11->gpu and `host.Dispatch()` for EnsureRebaseDispatch() + rebaseDispatch.
namespace EntranceSegment
{
	using PipelineSlots::Id;

	void OfferBPlanes(const void* host, uint64_t seq, int64_t generation, const pl_frame& rawB)
	{
		if (!host || seq == 0)
			return;
		Vpv::Capture::SourcePlaneSet setB;
		setB.seq = seq;
		setB.generation = generation;
		setB.planes = rawB.num_planes < 4 ? rawB.num_planes : 4;
		for (int i = 0; i < setB.planes; ++i)
		{
			setB.tex[size_t(i)] = rawB.planes[i].texture;
			setB.components[size_t(i)] = rawB.planes[i].components;
			for (int c = 0; c < 4; ++c)
				setB.componentMapping[size_t(i)][size_t(c)] = rawB.planes[i].component_mapping[c];
			setB.shiftX[size_t(i)] = rawB.planes[i].shift_x;
			setB.shiftY[size_t(i)] = rawB.planes[i].shift_y;
			setB.flipped[size_t(i)] = rawB.planes[i].flipped;
		}
		setB.repr = rawB.repr;
		setB.color = rawB.color;
		setB.crop = rawB.crop;
		setB.sourceBits = rawB.repr.bits.color_depth > 0 ? rawB.repr.bits.color_depth : rawB.repr.bits.sample_depth;
		setB.rgb = rawB.repr.sys == PL_COLOR_SYSTEM_RGB;
		setB.fullRange = rawB.repr.levels == PL_COLOR_LEVELS_FULL;
		setB.origin = "entrance B";
		Vpv::Capture::SourcePlanes::Offer(host, setB);
	}

	void PublishP0Decision(const void* host, const VpRebase::Decision& d, double fadeUsH, double fadeUsV, double periodUs)
	{
		VpRebase::OwnerFills::PublishDecision(host, d, fadeUsH, fadeUsV, periodUs);
	}

	void PublishSteadyP0Decision(const void* host, uint64_t seq, double factorX, double factorY, int kernel)
	{
		VpRebase::Decision d{};
		d.seq = seq;
		d.axis[VpRebase::kH].factor = d.axis[VpRebase::kH].from = factorX;
		d.axis[VpRebase::kH].weight = 1.0;
		d.axis[VpRebase::kV].factor = d.axis[VpRebase::kV].from = factorY;
		d.axis[VpRebase::kV].weight = 1.0;
		d.kernel = kernel;
		VpRebase::OwnerFills::PublishDecision(host, d);
	}

	void ClearP0Decision(const void* host)
	{
		VpRebase::OwnerFills::ClearDecision(host);
		VpRebase::OwnerFills::SetEntranceAheadActive(host, false);
	}

	pl_frame OwnedFrame(const OwnedEntrance& e, const pl_frame& raw)
	{
		if (e.identity || e.rawW <= 0 || e.rawH <= 0 || !e.frame.planes[0].texture)
			return raw;
		pl_frame out = e.frame;
		out.color = raw.color;
		out.repr.dovi = raw.repr.dovi;
		const double sx = static_cast<double>(e.frame.planes[0].texture->params.w) / e.rawW;
		const double sy = static_cast<double>(e.frame.planes[0].texture->params.h) / e.rawH;
		out.crop.x0 = static_cast<float>(e.frame.crop.x0 + (raw.crop.x0 - e.rawCrop.x0) * sx);
		out.crop.x1 = static_cast<float>(e.frame.crop.x1 + (raw.crop.x1 - e.rawCrop.x1) * sx);
		out.crop.y0 = static_cast<float>(e.frame.crop.y0 + (raw.crop.y0 - e.rawCrop.y0) * sy);
		out.crop.y1 = static_cast<float>(e.frame.crop.y1 + (raw.crop.y1 - e.rawCrop.y1) * sy);
		return out;
	}

	Stage StageFor(Id id)
	{
		switch (id)
		{
		case Id::ScalingRebase: return Stage::Rebase;
		case Id::RepairEncoding: return Stage::RepairEncoding;
		case Id::RepairDeband: return Stage::Deband;
		case Id::RepairTextureRestore: return Stage::Detail;
		case Id::RepairTemporalDetail: return Stage::TemporalDetail;
		case Id::ScalingRoute4k: return Stage::Route4k;
		case Id::ScalingRefine: return Stage::Refine;
		case Id::ScalingChromaUpscale: return Stage::Chroma;
		default: return Stage::None;
		}
	}

	bool Wired(Stage stage)
	{
		return stage == Stage::Rebase || stage == Stage::RepairEncoding || stage == Stage::TemporalDetail
			|| stage == Stage::Deband || stage == Stage::Detail || stage == Stage::Route4k || stage == Stage::Chroma;
	}

	struct Segment::Route4kState
	{
		Route4k::Module mod;
		Route4k::Config cfg;
		Route4k::Terms termDefaults;
		Route4k::PlanResult planned;
		AdaptiveDownscale::EdgeMapStageOrdinal edgeOrdinal;
		int deliveredW = 0, deliveredH = 0;
		int outputW = 0, outputH = 0;
		double postFactorX = 1.0, postFactorY = 1.0;
		bool temporal = false;
		bool hasPlan = false;
		bool fallbackEngaged = false;
		bool gpuAllocated = false;
		bool mainFailed = false;
		uint64_t planKey = 0;
		uint64_t failKey = 0;
		std::string statusLogged;
	};

	struct Segment::ChromaState
	{
		SteadyChroma::Gpu::Module steady;
		BasicChroma::Gpu::Module basic;
		Vpv::Chroma::PlayerUpsampleUndoGpu undoGpu;
		Vpv::Chroma::ChromaRepairModule repairMod;
		unsigned long long steadyCalls = 0;
		unsigned long long basicCalls = 0;
		unsigned long long repairCalls = 0;
		std::string lastEnlarger = "off";
		std::string fallbackLogged;
		bool fallbackEngaged = false;
                bool repairFallbackEngaged = false;
                std::string repairFallbackLogged;
                std::string lastUndoLogLine;
                uint64_t lastWarnCall = 0;
                std::string lastRepairFallback;
		bool gpuAllocated = false;
	};

	Segment::Segment(Host& host, const Bindings& bindings)
		: host(host), b(bindings), route4k(new Route4kState()), chroma(new ChromaState()),
		  entranceRingGen(std::make_shared<std::atomic<uint64_t>>(1u)) {}

	Segment::~Segment()
	{
		if (entranceRingGen)
			entranceRingGen->fetch_add(1u, std::memory_order_acq_rel);
		if (p6RunnerHost != nullptr)
		{
			VpRebase::OwnerFills::NoteRebaseRelease(p6RunnerHost);
			VpRebase::OwnerFills::ClearEntranceRunner(p6RunnerHost);
			VpRebase::OwnerFills::SetEntranceAheadActive(p6RunnerHost, false);
			p6RunnerHost = nullptr;
		}
	}

	void Segment::ReleaseRoute4kGpu()
	{
		if (!route4k || !route4k->gpuAllocated)
			return;
		// SCO-S-5: with no gpu nothing is released, so the generation, status and allocation flag stay as they are.
		pl_gpu gpu = host.Gpu();
		if (!gpu)
			return;
		entranceCache.Invalidate();
		route4k->mod.Release(gpu);
		route4k->edgeOrdinal.Reset();
		route4k->gpuAllocated = false;
		route4k->statusLogged.clear();
		++entranceGeneration;
	}

	unsigned long long Segment::SteadyChromaCalls() const
	{
		return chroma ? chroma->steadyCalls : 0ull;
	}

	unsigned long long Segment::ChromaRepairCalls() const
	{
		return chroma ? chroma->repairCalls : 0ull;
	}

	const std::string& Segment::LastChromaEnlarger() const
	{
		static const std::string kOff = "off";
		return chroma ? chroma->lastEnlarger : kOff;
	}

	void Segment::ReleaseChromaGpu(pl_gpu gpu)
	{
		if (!chroma)
			return;
		if (gpu)
		{
			chroma->steady.Release(gpu);
			chroma->basic.Release(gpu);
			chroma->undoGpu.Release(gpu);
		}
		if (chroma->fallbackEngaged)
		{
			host.ReleaseFallback("chroma upscale");
			chroma->fallbackEngaged = false;
		}
                if (chroma->repairFallbackEngaged)
                {
                        host.ReleaseFallback("chroma repair");
                        chroma->repairFallbackEngaged = false;
                }
                chroma->repairFallbackLogged.clear();
                chroma->lastRepairFallback.clear();
		chroma->fallbackLogged.clear();
		chroma->gpuAllocated = false;
		chroma->lastEnlarger = "off";
	}

	namespace
	{
		// NEW-04: single canonical Route4k key mixer shared by planKey, EpochFor, and RingKeyFor.
		// Includes Bicubic (B, C) so "bicubic" (0, 0.5) and "mitchell" (1/3, 1/3) never collide,
		// plus cfg.wBase and cfg.safeAntiring so live weight/antiring switches invalidate caches.
		void AddRoute4kKey(EntranceEpoch::Key& key, const Route4k::Config& cfg, const Route4k::Terms& termDefaults)
		{
			key.Add(static_cast<int>(cfg.mode))
				.Add(static_cast<int>(cfg.sharpFilter.kind)).Add(cfg.sharpFilter.radius)
				.Add(cfg.sharpFilter.B).Add(cfg.sharpFilter.C)
				.Add(ScalerKernels::EffectiveBlur(cfg.sharpFilter))
				.Add(static_cast<int>(cfg.safeFilter.kind)).Add(cfg.safeFilter.radius)
				.Add(cfg.safeFilter.B).Add(cfg.safeFilter.C)
				.Add(ScalerKernels::EffectiveBlur(cfg.safeFilter))
				.Add(static_cast<double>(cfg.sharpAntiring))
				.Add(static_cast<double>(cfg.safeAntiring))
				.Add(static_cast<double>(cfg.wBase))
				.Add(cfg.preferFloat32 ? 1 : 0)
				.Add(cfg.cflDownstream ? 1 : 0)
				.Add(static_cast<double>(termDefaults.edgeLo))
				.Add(static_cast<double>(termDefaults.edgeHi))
				.Add(static_cast<double>(termDefaults.grainLo))
				.Add(static_cast<double>(termDefaults.grainHi))
				.Add(static_cast<double>(termDefaults.grainFloor))
				.Add(static_cast<double>(termDefaults.motionStrength))
				.Add(static_cast<double>(termDefaults.motionSpeedLo))
				.Add(static_cast<double>(termDefaults.motionSpeedHi))
				.Add(static_cast<double>(termDefaults.motionFloor))
				.Add(static_cast<double>(termDefaults.motionSmoothMs));
		}
	}

	void Segment::PlanRoute4k(const std::string& mode, const std::string& sharp, const std::string& safe,
		double sharpAntiring, int fboFloat32, int deliveredW, int deliveredH, const pl_rect2df& targetCrop,
		int targetTexW, int targetTexH, bool temporal, const pl_rect2df& sourceCrop,
		const AdaptiveDownscale::Settings* adaptive, float frameSeconds, double wBase, const pl_frame* sourceFrame, bool cflDownstream)
	{
		if (!route4k)
			route4k.reset(new Route4kState());
		Route4k::Config cfg;
		cfg.cflDownstream = cflDownstream;
		cfg.mode = Route4k::ParseMode(mode);
		(void)Route4k::ParseKernel(sharp, cfg.sharpFilter);
		(void)Route4k::ParseKernel(safe, cfg.safeFilter);
		const double ar = std::isfinite(sharpAntiring) ? (std::max)(0.0, (std::min)(1.0, sharpAntiring)) : 0.5;
		cfg.sharpAntiring = static_cast<float>(ar);
		// W23-NX-S1-H3 / S5-L1: keep cfg.safeAntiring at Route4k::Config's default (0.5f); sharpAntiring is sharp-branch only.
		// NEW-03 (HybridBlend.h:14): thread live wBase = adaptiveUpscaleWBase * BitrateScale (B1/B2 parity).
		cfg.wBase = HybridBlend::SanitizeUnit(static_cast<float>(wBase));
		cfg.preferFloat32 = (fboFloat32 != 0);
		// W23-NX-S5-H1 / S1-M2: derive the display-fit full raster target from active crop scale (targetCrop / sourceCrop)
		// so pre-cropped scope/aspect-ratio bars and windowed outputs never distort or double-upscale Route4k.
		const double srcCropW = (std::isfinite(sourceCrop.x0) && std::isfinite(sourceCrop.x1))
			? std::fabs(static_cast<double>(sourceCrop.x1) - static_cast<double>(sourceCrop.x0)) : 0.0;
		const double srcCropH = (std::isfinite(sourceCrop.y0) && std::isfinite(sourceCrop.y1))
			? std::fabs(static_cast<double>(sourceCrop.y1) - static_cast<double>(sourceCrop.y0)) : 0.0;
		const double tgtCropW = (std::isfinite(targetCrop.x0) && std::isfinite(targetCrop.x1))
			? std::fabs(static_cast<double>(targetCrop.x1) - static_cast<double>(targetCrop.x0)) : 0.0;
		const double tgtCropH = (std::isfinite(targetCrop.y0) && std::isfinite(targetCrop.y1))
			? std::fabs(static_cast<double>(targetCrop.y1) - static_cast<double>(targetCrop.y0)) : 0.0;
		const int cropW = RampMath::ClampFiniteSpanToInt(targetCrop.x0, targetCrop.x1, false);
		const int cropH = RampMath::ClampFiniteSpanToInt(targetCrop.y0, targetCrop.y1, false);
		const int outW = (srcCropW > 0.5 && tgtCropW > 0.5 && deliveredW > 0)
			? (std::max)(1, RampMath::ClampFiniteSpanToInt(0.0, static_cast<double>(deliveredW) * (tgtCropW / srcCropW), false))
			: (targetTexW > 0 ? targetTexW : cropW);
		const int outH = (srcCropH > 0.5 && tgtCropH > 0.5 && deliveredH > 0)
			? (std::max)(1, RampMath::ClampFiniteSpanToInt(0.0, static_cast<double>(deliveredH) * (tgtCropH / srcCropH), false))
			: (targetTexH > 0 ? targetTexH : cropH);
		Route4k::Terms termDefaults;
		if (adaptive)
		{
			termDefaults.edgeLo = adaptive->edgeLo;
			termDefaults.edgeHi = adaptive->edgeHi;
			termDefaults.grainLo = adaptive->grainLo;
			termDefaults.grainHi = adaptive->grainHi;
			termDefaults.grainFloor = adaptive->grainFloor;
			termDefaults.motionStrength = adaptive->motionStrength;
			termDefaults.motionSpeedLo = adaptive->motionSpeedLo;
			termDefaults.motionSpeedHi = adaptive->motionSpeedHi;
			termDefaults.motionFloor = adaptive->motionFloor;
			termDefaults.motionSmoothMs = adaptive->motionSmoothMs;
		}
		if (std::isfinite(frameSeconds) && frameSeconds > 0.0f)
			termDefaults.frameSeconds = frameSeconds;
		route4k->cfg = cfg;
		route4k->termDefaults = termDefaults;
		route4k->deliveredW = deliveredW;
		route4k->deliveredH = deliveredH;
		route4k->outputW = outW;
		route4k->outputH = outH;
		route4k->temporal = temporal;
		const double fx = rebaseFactorX(), fy = rebaseFactor();
		route4k->postFactorX = fx;
		route4k->postFactorY = fy;
		route4k->planned = Route4k::PlanResult();
		route4k->hasPlan = true;
		EntranceEpoch::Key pk;
		pk.Add(deliveredW).Add(deliveredH)
			.Add(outW).Add(outH)
			.Add(fx).Add(fy);
		AddRoute4kKey(pk, cfg, termDefaults);
		const uint64_t planKey = pk.Value();
		if (planKey != route4k->failKey)
			route4k->mainFailed = false;
		route4k->planKey = planKey;
		if (temporal || cfg.mode == Route4k::Mode::Off || deliveredW <= 0 || deliveredH <= 0)
		{
			ReleaseRoute4kGpu();
			route4k->mainFailed = false;
			route4k->failKey = 0;
			if (route4k->fallbackEngaged)
			{
				host.ReleaseFallback("4K route");
				route4k->fallbackEngaged = false;
			}
			return;
		}
		if (route4k->mainFailed && route4k->failKey == planKey)
		{
			// W23-NX-S1-M1: previous Main apply failed for this exact plan; keep PostScalingFactor at rebase
			// and keep the "4K route" fallback visibly engaged until geometry or config changes.
			ReleaseRoute4kGpu();
			return;
		}
		const int inW = fx < 1.0 ? SourceRebase::Scaled(deliveredW, fx) : deliveredW;
		const int inH = fy < 1.0 ? SourceRebase::Scaled(deliveredH, fy) : deliveredH;
		route4k->planned = Route4k::Plan(inW, inH, deliveredW, deliveredH, outW, outH,
			fx < 1.0 || fy < 1.0, slots().Runs(Id::ScalingRoute4k), slots().OriginalPathway(), cfg);
		if (route4k->planned.shouldRun)
		{
			// SEAM-26 pre-flight: verify GPU/dispatch, storable float compute format, and (when provided)
			// live source plane readiness before advertising routed PostScalingFactorX/Y to CoreSegments.
			const pl_gpu gpu = host.Gpu();
			const pl_dispatch disp = gpu ? host.Dispatch() : nullptr;
			const auto storableCaps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE);
			std::string preflightFail;
			if (!gpu || !disp)
			{
				preflightFail = "no GPU or dispatch";
			}
			else if (!pl_find_fmt(gpu, PL_FMT_FLOAT, 1, cfg.preferFloat32 ? 32 : 16, 0, storableCaps) &&
				!(cfg.preferFloat32 && pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 16, 0, storableCaps)))
			{
				preflightFail = "no storable float format";
			}
			else if (sourceFrame != nullptr)
			{
				if (sourceFrame->num_planes <= 0 || sourceFrame->num_planes > PL_MAX_PLANES)
				{
					preflightFail = "invalid plane count";
				}
				else
				{
					for (int p = 0; p < sourceFrame->num_planes; ++p)
					{
						const pl_tex pt = sourceFrame->planes[p].texture;
						if (!pt || !pt->params.sampleable || !pt->params.format ||
							pt->params.w <= 0 || pt->params.h <= 0)
						{
							preflightFail = "plane " + std::to_string(p) + " is not sampleable";
							break;
						}
					}
				}
			}
			if (!preflightFail.empty())
			{
				route4k->planned.shouldRun = false;
				route4k->postFactorX = fx;
				route4k->postFactorY = fy;
				if (!CrossfadeRebaseActive())
					ReleaseRoute4kGpu();
				const FallbackCatalog::Decision fb =
					FallbackCatalog::Engaged("4K route", "4K route: off (" + preflightFail + ")");
				host.EngageFallback(fb.id, fb.reason);
				route4k->fallbackEngaged = true;
				return;
			}
			// S3-B2: effective post-entrance crop scale relative to delivered renderImage.crop.
			// SourceRebase scales delivered -> inW/inH; Route4k scales inW/inH -> dstW/dstH.
			route4k->postFactorX = static_cast<double>(route4k->planned.geometry.dstW) / static_cast<double>(deliveredW);
			route4k->postFactorY = static_cast<double>(route4k->planned.geometry.dstH) / static_cast<double>(deliveredH);
		}
		else
		{
			if (!CrossfadeRebaseActive())
				ReleaseRoute4kGpu();
			if (route4k->fallbackEngaged)
			{
				host.ReleaseFallback("4K route");
				route4k->fallbackEngaged = false;
			}
		}
	}

	void Segment::SetRoute4kCflDownstream(bool cflDownstream)
	{
		if (route4k && route4k->cfg.cflDownstream != cflDownstream)
		{
			route4k->cfg.cflDownstream = cflDownstream;
			route4k->hasPlan = false;
			route4k->planKey = 0;
			entranceCache.Invalidate();
		}
	}

	void Segment::SetActivePicture(const pl_rect2df& lumaPx)
	{
		rebaseActivePicturePx = lumaPx;
		if (b.sourceRebase)
			b.sourceRebase->SetActivePicture(lumaPx);
	}

	void Segment::ResetRoute4k()
	{
		if (!route4k)
			return;
		ReleaseRoute4kGpu();
		route4k->cfg = Route4k::Config();
		route4k->termDefaults = Route4k::Terms();
		route4k->planned = Route4k::PlanResult();
		route4k->deliveredW = route4k->deliveredH = 0;
		route4k->outputW = route4k->outputH = 0;
		route4k->postFactorX = 1.0;
		route4k->postFactorY = 1.0;
		route4k->temporal = false;
		route4k->hasPlan = false;
		route4k->mainFailed = false;
		route4k->planKey = 0;
		route4k->failKey = 0;
		route4k->statusLogged.clear();
		if (route4k->fallbackEngaged)
		{
			host.ReleaseFallback("4K route");
			route4k->fallbackEngaged = false;
		}
	}

	double Segment::PostScalingFactorX() const
	{
		return (route4k && route4k->hasPlan && !route4k->mainFailed && route4k->planned.shouldRun)
			? route4k->postFactorX : rebaseFactorX();
	}

	double Segment::PostScalingFactorY() const
	{
		return (route4k && route4k->hasPlan && !route4k->mainFailed && route4k->planned.shouldRun)
			? route4k->postFactorY : rebaseFactor();
	}

	std::vector<Stage> Plan(const PipelineSlots::Registry& registry)
	{
		std::vector<Stage> plan;
		for (Id id : registry.ActiveEntrance())
		{
			const Stage stage = StageFor(id);
			if (stage != Stage::None)
				plan.push_back(stage);
		}
		return plan;
	}

	std::vector<SegmentRunner::StageInfo> EntranceStageInfo(const PipelineSlots::Registry& registry)
	{
		using SegmentRunner::StageInfo;
		std::vector<StageInfo> s;
		for (Id id : registry.CurrentOrder())
		{
			if (!PipelineSlots::IsEntranceStage(id))
				continue;
			const PipelineSlots::Contract c = PipelineSlots::ContractOf(id);
			StageInfo info;
			info.slot = id;
			info.name = "";
			info.role = SegmentRunner::Role::Vp;
			info.needs.res = c.needRes;
			info.needs.light = PipelineSlots::Light::Codes;   // S1 works on the coded source planes
			info.needs.format = SegmentRunner::Format::Any;
			info.needs.range = SegmentRunner::Range::Any;
			info.needs.vectors = false;     // every S1 stage uses vectors when valid, else runs without
			info.gives = SegmentRunner::StageContract{ c.giveRes, 0, 0, 0, false };   // 0 = unchanged
			info.modifies = c.modifies;
			s.push_back(info);
		}
		return s;
	}

	SegmentRunner::Flow EntranceEntry()
	{
		SegmentRunner::Flow f;
		f.res = PipelineSlots::Res::Delivered;
		f.light = PipelineSlots::Light::Codes;          // the source planes as coded (YCbCr / RGB codes)
		f.format = SegmentRunner::Format::Any;         // capture planes: unorm; re-based: r16 or fp16
		f.range = SegmentRunner::Range::Extended;       // BTB/WTW carried (owner rule)
		f.vectorsValid = false;                         // optional for every S1 stage
		return f;
	}

	// ---- the one call ----------------------------------------------------------------------

	bool Segment::Run(const Request& request, pl_frame& frame)
	{
		StageRun run;
		run.sequence = request.sequence;
		run.pictureSequence = request.sequence;
		if (request.path == Path::CrossfadeFrom)
		{
			// Hunt 3 (crossfade lead): the crossfade's path being left carries the stages the path
			// being entered has, from its own (un-re-based) picture at the factors faded from.
			run.path = Path::CrossfadeFrom;
			run.factorX = *b.rebaseFromFactorX;
			run.factorY = *b.rebaseFromFactor;
			run.hasKernelOverride = request.hasKernelOverride;
			run.kernelOverride = request.kernelOverride;
			RunStages(run, frame);
			return run.ready;
		}
		run.factorX = rebaseFactorX();
		run.factorY = rebaseFactor();
		if (request.path == Path::Extra)
		{
			// Pipeline skeleton (B3/R2): a de-judder extra runs the same entrance stage list as the
			// main frame (re-base, VP deband per frame, the detail stages' decision of its source
			// frame), with the extra's own module slots.
			run.path = Path::Extra;
			RunStages(run, frame);
			LogCounters();
			return run.ready;
		}
		if (request.perPicture)
		{
			// The per-picture stages, never advancing (the extra's path; the detail stages keep B's
			// history - they skip this picture rather than restart).
			run.path = Path::Extra;
			RunStages(run, frame);
			return run.ready;
		}
		run.path = Path::Main;
		run.source = request.source;
		run.phasePicture = request.phasePicture;
		run.cadenceRepeat = request.cadenceRepeat;
		run.nextSequence = request.nextSequence;
		run.image = request.image;
		run.aFrame = *request.source;
		// The same decision as before; the slot switches are tested first, so a switched-off slot's
		// module is not even asked (pure getters: the result is unchanged).
		auto historyNeeded = [&]()
		{
			return (detailPulseRuns() && b.detailPulse->HistorySequence() != request.sequence) ||
				(textureRestoreRuns() && b.textureRestore->HistorySequence() != request.sequence);
		};
		run.aNeeded = request.phasePicture && !request.cadenceRepeat &&
			((debandThreshold() > 0.0 && slots().Runs(Id::RepairDeband)) ||
			 (slots().Runs(Id::RepairTemporalDetail) && b.tdHost != nullptr &&
			  b.tdHost->CurrentMode() == TdV2::Mode::On &&
			  !b.tdHost->HasProcessedMainHistory(request.sequence)) ||
			 (slots().Runs(Id::RepairTextureRestore) && historyNeeded()));
		RunMain(run, frame);
		return run.ready;
	}

	// ---- the stage walk ----------------------------------------------------------------------

	// Everything a cached entrance result depends on (VP-V/core/EntranceEpoch.h; audit blocker 1):
	// the frame itself (planes, crop, representation, colour), every stage's parameters, the
	// detail stages' vector fields and bitrate quality, and the generation moved by any other use
	// of the modules' output textures.
	// withGeneration false: the B3 ring's key (its pictures are owned copies, so a module writing
	// its textures again does not change them).
	uint64_t Segment::EpochFor(const pl_frame& source, bool withGeneration) const
	{
		static const VpDebander::Params kDefaultVpDebandParams{};
		static const DetailPulse::Params kDefaultDetailPulseParams{};
		static const TextureRestore::Params kDefaultTextureRestoreParams{};
		const VpDebander::Params& vpDebandParams = b.vpDebandParams ? *b.vpDebandParams : kDefaultVpDebandParams;
		const DetailPulse::Params& detailPulseParams = b.detailPulseParams ? *b.detailPulseParams : kDefaultDetailPulseParams;
		const TextureRestore::Params& textureRestoreParams = b.textureRestoreParams ? *b.textureRestoreParams : kDefaultTextureRestoreParams;
		EntranceEpoch::Key key;
		key.Add(withGeneration ? entranceGeneration : 0);
		// The ring (withGeneration false) keys by the unique source sequence and content, not by the
		// texture the frame was uploaded into (its pictures are owned copies).
		EntranceEpoch::AddFrame(key, source, withGeneration);
		key.Add(rebaseFactor()).Add(rebaseFactorX())
			.Add(b.sourceRebase ? b.sourceRebase->Kernel() : -1);
		if (rebaseFactor() < 1.0 || rebaseFactorX() < 1.0)
		{
			key.Add(static_cast<double>(rebaseActivePicturePx.x0))
				.Add(static_cast<double>(rebaseActivePicturePx.y0))
				.Add(static_cast<double>(rebaseActivePicturePx.x1))
				.Add(static_cast<double>(rebaseActivePicturePx.y1));
		}
		key.Add(debandThreshold()).Add(vpDebandParams.thresholdCodes).Add(vpDebandParams.radiusScale);
		key.Add(static_cast<const void*>(vpDebandParams.field)).Add(static_cast<const void*>(vpDebandParams.grainError));
		key.Add(vpDebandParams.fieldScale).Add(vpDebandParams.fieldScaleX).Add(vpDebandParams.sequence);
		key.Add((detailPulseRuns() ? 1 : 0) | (textureRestoreRuns() ? 2 : 0));
		key.Add(detailPulseParams.sequence).Add(static_cast<const void*>(detailPulseParams.field)).Add(detailPulseParams.bitrateQuality)
			.Add(detailPulseParams.fieldScale).Add(detailPulseParams.fieldScaleX).Add(detailPulseParams.planeLines).Add(detailPulseParams.cap);
		key.Add(textureRestoreParams.sequence).Add(static_cast<const void*>(textureRestoreParams.field)).Add(textureRestoreParams.bitrateQuality)
			.Add(textureRestoreParams.fieldScale).Add(textureRestoreParams.fieldScaleX).Add(textureRestoreParams.planeLines).Add(textureRestoreParams.cap);
		// The registry's entrance (slot switches, order) changes the result as well.
		for (Id id : slots().ActiveEntrance())
			key.Add(static_cast<int>(id));
		// Unconditionally mix tdHost->EpochSignature() matching RingKeyFor() so entranceCache
		// invalidates whenever TD transitions (including Off <-> Shadow where slot is Placeholder).
		key.Add(b.tdHost ? b.tdHost->EpochSignature() : 0ull);
                const std::string chromaUpMode = b.chromaUpscaleVp ? *b.chromaUpscaleVp : std::string("off");
                key.Add(chromaUpMode);
		key.Add(b.chromaRepair ? *b.chromaRepair : std::string("off"));
                key.Add((b.hasExplicitChromaSiting && *b.hasExplicitChromaSiting) ? 1 : 0);
                if ((chromaUpMode == "steady" || chromaUpMode == "lanczos3") &&
                        !(rebaseFactor() < 1.0 || rebaseFactorX() < 1.0))
                {
                        key.Add(static_cast<double>(rebaseActivePicturePx.x0))
                                .Add(static_cast<double>(rebaseActivePicturePx.y0))
                                .Add(static_cast<double>(rebaseActivePicturePx.x1))
                                .Add(static_cast<double>(rebaseActivePicturePx.y1));
                }
		if (route4k && route4k->cfg.mode != Route4k::Mode::Off && !route4k->temporal)
		{
			key.Add(route4k->deliveredW).Add(route4k->deliveredH)
				.Add(route4k->outputW).Add(route4k->outputH)
				.Add(route4k->mainFailed ? 1 : 0);
			AddRoute4kKey(key, route4k->cfg, route4k->termDefaults);
		}
		return key.Value();
	}

	void Segment::NoteSourceFrame(uint64_t sequence)
	{
		if (sequence != 0 && sequence != entranceLastSourceSequence)
		{
			entranceLastSourceSequence = sequence;
			++entranceSourceFrames;
		}
	}

	// Runs the active entrance stages on `frame` for one call site (the registry's order; a
	// placeholder slot has no stage and never runs: zero cost).
	void Segment::RunStages(StageRun& run, pl_frame& frame)
	{
		if (!slots().ActiveEntrance().empty())
		{
			++entranceStageRuns;
			host.OnStagesRun();   // entrance_gpu_drain (group E): the drain sees every entrance run
		}
		if (run.path == Path::Main && !StatelessNow())
		{
			const unsigned long long before = entranceStateful.breaks;
			const uint64_t last = entranceStateful.Newest();   // the last run, or the floor right after a restart
			NoteStatefulRun(run.sequence);
			if (entranceStateful.breaks != before && entranceStateful.breaks <= 3)
				DebugLog::Log("Entrance once (B3): stateful run out of sequence (source %llu after %llu; phase picture %d, A alongside %d, repeat %d)",
					static_cast<unsigned long long>(run.sequence), static_cast<unsigned long long>(last), run.phasePicture ? 1 : 0,
					run.aNeeded ? 1 : 0, run.cadenceRepeat ? 1 : 0);
		}
		if (run.path != Path::Main || run.phasePicture)
			++entranceGeneration;   // the modules' output textures are about to change
		// The re-base slot switched off (pipeline_slots_off, Original pathway): its float-intermediate
		// note no longer applies (audit F3; Rebase() is not called then).
		if (run.path == Path::Main && !rebaseFormatNoteLogged.empty() && !slots().Runs(Id::ScalingRebase))
		{
			rebaseFormatNoteLogged.clear();
			host.ReleaseFallback("re-base precision");
		}
		if (run.path == Path::Main && route4k && route4k->fallbackEngaged && !slots().Runs(Id::ScalingRoute4k))
		{
			host.ReleaseFallback("4K route");
			route4k->fallbackEngaged = false;
		}
                if (run.path == Path::Main && b.bypassLibplaceboChromaShift)
			*b.bypassLibplaceboChromaShift = false;
		if (run.path == Path::Main && chroma && chroma->fallbackEngaged && !slots().Runs(Id::ScalingChromaUpscale))
		{
			host.ReleaseFallback("chroma upscale");
			chroma->fallbackLogged.clear();
			chroma->fallbackEngaged = false;
			chroma->lastEnlarger = "off";
		}
                if (run.path == Path::Main && chroma && chroma->repairFallbackEngaged && !slots().Runs(Id::RepairEncoding))
                {
                        host.ReleaseFallback("chroma repair");
                        chroma->repairFallbackEngaged = false;
                        chroma->repairFallbackLogged.clear();
                        chroma->lastRepairFallback.clear();
                }
		for (Id id : slots().ActiveEntrance())
		{
			const int span = host.BeginStageSpan(PipelineSlots::Get(id).name);   // efficiency timers T2 (WP-5)
			if (::ComputeOnce::Enabled()) GpuAttribution::Watch(host.Dispatch(), "rebase");   // compute-once detector 3: the entrance dispatch (idempotent)
			switch (StageFor(id))
			{
			case Stage::Rebase: Rebase(run, frame); break;
			case Stage::RepairEncoding: RepairEncodingChroma(run, frame); break;
			case Stage::TemporalDetail: TemporalDetail(run, frame); break;
			case Stage::Deband: Deband(run, frame); break;
			case Stage::Detail: Detail(run, frame); break;
			case Stage::Route4k: Route4k(run, frame); break;
			case Stage::Chroma: ChromaUpscale(run, frame); break;
			case Stage::RepairA:   // the held repair (A) slot: a placeholder until the net runner is wired
			case Stage::Refine:
			{
				// Placeholders: never active without a component (zero cost); if one registers its slot
				// before its stage exists, the picture passes through unchanged (byte-identical).
				pl_frame passed{};
				(void)Placeholder(frame, passed);
				frame = passed;
				break;
			}
			default: break;
			}
			host.EndStageSpan(span);
			if (!run.ready)
				return;
		}
	}

	// The main draw: the cached entrance result for a picture drawn as itself, else the stages.
	void Segment::RunMain(StageRun& run, pl_frame& frame)
	{
		const bool cacheable = !run.phasePicture && run.sequence != 0;
		// B3 switched off live: the ring's textures go (render thread).
		if (!Once() && entranceRingBytesLogged > 0 && host.Gpu())
			ReleaseRing(host.Gpu());
		// W23-NX-S1-H2 + W6-CARBON HIGH-02: free Route4k VRAM immediately when disabled/bypassed, except during an active rebase crossfade.
		if (route4k && route4k->gpuAllocated && !CrossfadeRebaseActive() && (!route4k->hasPlan || !route4k->planned.shouldRun || !slots().Runs(Id::ScalingRoute4k)) && host.Gpu())
			ReleaseRoute4kGpu();
                // F2-06: free STEADY/BasicChroma GPU textures eagerly when slot 120 is disabled, "off", or Original pathway is active.
                if (chroma && chroma->gpuAllocated)
                {
                        const bool chromaOff = !b.chromaUpscaleVp || *b.chromaUpscaleVp == "off";
                        if ((slots().OriginalPathway() || !slots().Runs(Id::ScalingChromaUpscale) || chromaOff) && host.Gpu())
                                ReleaseChromaGpu(host.Gpu());
                }
		// B3: a picture drawn as itself is A's processed picture, kept (owned) in the ring.
		const bool once = cacheable && Once();
		auto syncBypassFromFrame = [&](const pl_frame& f) {
			if (!b.bypassLibplaceboChromaShift)
				return;
			const bool fullSizeZeroShift =
				!slots().OriginalPathway() &&
				f.num_planes >= 2 && f.planes[0].texture && f.planes[1].texture &&
				f.planes[1].texture->params.w == f.planes[0].texture->params.w &&
				f.planes[1].texture->params.h == f.planes[0].texture->params.h &&
				std::fabs(f.planes[1].shift_x) < 1e-6f &&
				std::fabs(f.planes[1].shift_y) < 1e-6f;
			*b.bypassLibplaceboChromaShift = fullSizeZeroShift;
		};
		const uint64_t ringKey = once ? RingKey(frame) : 0;
		if (once)
			if (const OwnedEntrance* owned = entranceRing.Find(run.sequence, ringKey, Role::A))
			{
				frame = OwnedFrame(*owned, frame);
				syncBypassFromFrame(frame);
				++entranceReuses;
				DetailLookAhead(run);
				return;
			}
		const pl_frame rawFrame = frame;
		const uint64_t epoch = cacheable ? EpochFor(frame) : 0;
		if (cacheable)
			if (const pl_frame* hit = entranceCache.Find(run.sequence, epoch))
			{
				frame = *hit;
				syncBypassFromFrame(frame);
				++entranceReuses;
				if (once)
				{
					++entranceOnceA;
					(void)StoreOwned(run.sequence, ringKey, Role::A, rawFrame, frame);
				}
				DetailLookAhead(run);
				return;
			}
		RunStages(run, frame);
		++entranceRuns;
		if (cacheable)
			entranceCache.Store(run.sequence, epoch, frame);
		else
			entranceCache.Invalidate();
		if (once)
		{
			++entranceOnceA;
			(void)StoreOwned(run.sequence, ringKey, Role::A, rawFrame, frame);
		}
		LogCounters();
	}

	void Segment::LogCounters()
	{
		// The "Entrance cost" / "Entrance stages" lines and their cadence live in the diagnostics adapter.
		VpDiagnostics::EntranceCounters c = {
			entranceStageRuns, entranceSourceFrames, entranceRuns, entranceReuses, entranceOnceA, entranceOnceB,
			entranceOnceReused, entranceOncePictures, entranceOnceFallbacks, entranceStateful.breaks, Once(), entranceOnceFallbackFrames,
			entranceStateful.restarts };
		VpDiagnostics::LogEntranceCounters(c, entranceCostLoggedAt);
	}

	void Segment::Invalidate()
	{
		if (entranceRingGen)
			entranceRingGen->fetch_add(1u, std::memory_order_acq_rel);
		entranceCache.Invalidate();
		entranceRing.Invalidate();
		if (route4k)
		{
			route4k->mainFailed = false;
			route4k->failKey = 0;
		}
	}

	void Segment::ReleaseDevice(pl_gpu gpu)
	{
		if (p6RunnerHost != nullptr)
		{
			VpRebase::OwnerFills::NoteRebaseRelease(p6RunnerHost);
			VpRebase::OwnerFills::ClearEntranceRunner(p6RunnerHost);
			VpRebase::OwnerFills::SetEntranceAheadActive(p6RunnerHost, false);
			p6RunnerHost = nullptr;
		}
		entranceCache.Invalidate();         // the cached entrance result pointed at those textures
		ReleaseRing(gpu);                   // B3: the processed pictures' own copies
		if (route4k)
		{
			route4k->mod.Release(gpu);
			route4k->gpuAllocated = false;
			route4k->mainFailed = false;
			route4k->failKey = 0;
			route4k->statusLogged.clear();
			if (route4k->fallbackEngaged)
			{
				host.ReleaseFallback("4K route");
				route4k->fallbackEngaged = false;
			}
		}
		ReleaseChromaGpu(gpu);
		++entranceGeneration;
		debandFailLogged.clear();
	}

	void Segment::OnceSwitchedOff()
	{
		if (p6RunnerHost != nullptr)
			VpRebase::OwnerFills::SetEntranceAheadActive(p6RunnerHost, false);
		entranceOnceNote.clear();
		host.ReleaseFallback("entrance once");
		host.ReleaseFallback("entrance once fill");
		// Its textures are freed on the render thread (RunMain), never from here.
	}

	// ---- B3: the input side once per source frame (pipeline_entrance_once, ADR-0024) ----

	// No stage that runs on this frame keeps state across frames (the re-base alone; the debander
	// idle; the detail stages off): then B processed ahead IS what B's own draw computes, and the
	// ring keeps it as B's A - the input side runs exactly once per source frame. A stage not
	// listed here counts as stateful (a new module states it explicitly).
	bool Segment::StatelessNow() const
	{
		for (Id id : slots().ActiveEntrance())
			switch (id)
			{
			case Id::ScalingRebase: break;
                        case Id::RepairEncoding: break; // log-only metadata/policy pass (no cross-frame pixel state)
                        case Id::ScalingChromaUpscale: break; // stateless per-frame chroma upscale
			case Id::RepairDeband: if (debandThreshold() > 0.0) return false; break;
			case Id::RepairTextureRestore: if (detailPulseRuns() || textureRestoreRuns()) return false; break;
			case Id::ScalingRoute4k:
				if (route4k && route4k->cfg.mode != Route4k::Mode::Off && !route4k->temporal &&
					AdaptiveDownscale::MotionSanitizeUnit(route4k->termDefaults.motionStrength) > 0.0f)
					return false;
				break;
			default: return false;
			}
		return true;
	}

	// The ring's key for a source frame: the frame (crop, range, colour - not the texture it was
	// uploaded into), the re-base and the active stages. The stages' per-frame parameters (the
	// readings, the vector field) are deliberately NOT in it: a source frame's processed picture,
	// once made (as A, or ahead as B with B's own field), is that frame's picture for its whole
	// time - the input side once per source frame, B ahead identical to B drawn as A. Any settings
	// apply invalidates the ring (Invalidate).
	uint64_t Segment::RingKey(const pl_frame& raw) const
	{
		const int kern = b.sourceRebase ? b.sourceRebase->Kernel() : -1;
		return RingKeyFor(raw, rebaseFactorX(), rebaseFactor(), kern);
	}

	uint64_t Segment::RingKeyFor(const pl_frame& raw, double fx, double fy, int kernel) const
	{
		const int effectiveKernel = (kernel == -2) ? (b.sourceRebase ? b.sourceRebase->Kernel() : -1) : kernel;
		EntranceEpoch::Key key;
		key.Add(0x5354415445ull);
		// The planes' layout, the codes' meaning and the crop (what the stages read); the per-frame
		// HDR metadata is applied from the drawn frame (OwnedFrame), so B made ahead with A's
		// descriptor is found by B's own draw (audit MED 4).
		key.Add(raw.num_planes);
		for (int i = 0; i < raw.num_planes && i < 4; ++i)
		{
			const pl_tex t = raw.planes[i].texture;
			key.Add(t ? t->params.w : 0).Add(t ? t->params.h : 0).Add(static_cast<const void*>(t ? t->params.format : nullptr));
			key.Add(raw.planes[i].components);
			key.Add(raw.planes[i].flipped ? 1 : 0).Add(raw.planes[i].shift_x).Add(raw.planes[i].shift_y);
			for (int c = 0; c < 4; ++c)
				key.Add(raw.planes[i].component_mapping[c]);
		}
		key.Add(static_cast<int>(raw.repr.sys)).Add(static_cast<int>(raw.repr.levels)).Add(static_cast<int>(raw.repr.alpha));
		key.Add(raw.repr.bits.sample_depth).Add(raw.repr.bits.color_depth).Add(raw.repr.bits.bit_shift);
		key.Add(static_cast<int>(raw.color.primaries)).Add(static_cast<int>(raw.color.transfer));
		// The crop IS in the key: the stages read it (re-base geometry, the active picture), and a
		// start-up crop hold releasing must re-process a repeated frame (2026-10-24, still-frame
		// identity with B3 on vs off). Only the per-frame HDR metadata stays out.
		key.Add(raw.crop.x0).Add(raw.crop.y0).Add(raw.crop.x1).Add(raw.crop.y1);
		key.Add(fy).Add(fx).Add(effectiveKernel);
		if (fy < 1.0 || fx < 1.0)
		{
			key.Add(static_cast<double>(rebaseActivePicturePx.x0))
				.Add(static_cast<double>(rebaseActivePicturePx.y0))
				.Add(static_cast<double>(rebaseActivePicturePx.x1))
				.Add(static_cast<double>(rebaseActivePicturePx.y1));
		}
		for (Id id : slots().ActiveEntrance())
			key.Add(static_cast<int>(id));
		key.Add(b.tdHost ? b.tdHost->EpochSignature() : 0ull);
                const std::string chromaUpMode = b.chromaUpscaleVp ? *b.chromaUpscaleVp : std::string("off");
                key.Add(chromaUpMode);
                key.Add(b.chromaRepair ? *b.chromaRepair : std::string("off"));
                key.Add((b.hasExplicitChromaSiting && *b.hasExplicitChromaSiting) ? 1 : 0);
                if ((chromaUpMode == "steady" || chromaUpMode == "lanczos3") && !(fy < 1.0 || fx < 1.0))
                {
                        key.Add(static_cast<double>(rebaseActivePicturePx.x0))
                                .Add(static_cast<double>(rebaseActivePicturePx.y0))
                                .Add(static_cast<double>(rebaseActivePicturePx.x1))
                                .Add(static_cast<double>(rebaseActivePicturePx.y1));
                }
		if (route4k && route4k->cfg.mode != Route4k::Mode::Off && !route4k->temporal)
		{
			key.Add(route4k->deliveredW).Add(route4k->deliveredH)
				.Add(route4k->outputW).Add(route4k->outputH)
				.Add(route4k->mainFailed ? 1 : 0);
			AddRoute4kKey(key, route4k->cfg, route4k->termDefaults);
		}
		return key.Value();
	}

	// Visible, never silent (owner rule): which pictures took the per-picture stages and why.
	// Audit HIGH 2: a fallback stays shown for its whole source frame (a picture made with the
	// fallback in the same call never releases it); released only by a source frame that runs
	// without one.
	void Segment::OnceFallback(const std::string& why)
	{
		++entranceOnceFallbacks;
		if (entranceOnceFallbackFor != entranceOnceCurrentA)
			++entranceOnceFallbackFrames;
		entranceOnceFallbackFor = entranceOnceCurrentA;
		if (why != entranceOnceNote)
		{
			entranceOnceNote = why;
			host.EngageFallback("entrance once", why + "; those pictures take the per-picture stages");
		}
	}

	void Segment::OnceWorking()
	{
		++entranceOncePictures;
		if (!entranceOnceNote.empty() && entranceOnceFallbackFor != entranceOnceCurrentA)
		{
			entranceOnceNote.clear();
			host.ReleaseFallback("entrance once");
		}
	}

	// A stateful main run for an EARLIER source frame than one already run (A after B was processed
	// as B's A: the hold chain and the history would restart). A forward skip is a capture gap.
	bool StatefulChain::Note(uint64_t sequence)
	{
		if (sequence == 0)
			return false;
		const uint64_t bound = last != 0 ? last : floor;
		const bool broken = bound != 0 && sequence < bound;
		if (broken)
			++breaks;
		last = (std::max)(bound, sequence);
		floor = 0;
		return broken;
	}

	bool StatefulChain::Restart(uint64_t sequence)
	{
		if (last == 0 && floor == 0)
			return false;
		const uint64_t ended = last != 0 ? last : floor;
		++restarts;
		last = 0;
		floor = sequence != 0 ? sequence : ended;
		return true;
	}

	// The rule is StatefulChain::Note (EntranceSegment.h; pinned on the CPU by EntranceSegmentTests).
	void Segment::NoteStatefulRun(uint64_t sequence)
	{
		(void)entranceStateful.Note(sequence);
	}

	// fix-A (2026-11-15, ER/EM "1 stateful history breaks"): the re-base warm-up gate (FX-RB) lets the
	// re-base start mid source frame; the planner then forgets the debander's hold and the detail histories
	// (plane-sized, EntrancePlanner.inl). The ring's A for the current frame was made at the old factor (its
	// key no longer matches), so A is processed again at the new size AFTER B was processed as B's A at the
	// old one. That run begins the new chain: the old chain was ended deliberately, nothing restarts by
	// accident. Only a deliberate restart ends the chain here; every other earlier-frame run still counts.
	// Gate SHOULD 1 (gate-C5-set1 SET 2 A1): the restart leaves a floor at A (`sourceSequence`, the frame being
	// drawn), so the first run after it is still checked: A's own re-run passes, an older frame is a break.
	void Segment::StatefulHistoriesRestarted(uint64_t sourceSequence)
	{
		const uint64_t ended = entranceStateful.Newest();
		if (!entranceStateful.Restart(sourceSequence))
			return;   // no chain yet: nothing to end
		if (entranceStateful.restarts <= 3)
			DebugLog::Log("Entrance once (B3): stateful histories restarted on purpose (re-base factor change at source %llu; chain ended at %llu)",
				static_cast<unsigned long long>(sourceSequence), static_cast<unsigned long long>(ended));
	}

	// Test only (VP_TEST_ENTRANCE_ONCE_FALLBACK_EVERY=N): every Nth picture between frames takes
	// the late fallback, so the harness proves the stateful stages never restart (HIGH 1).
	bool Segment::ForcedFallback()
	{
		if (!entranceOnceForcedRead)
		{
			entranceOnceForcedRead = true;
			// The process environment (the harness sets it with SetEnvironmentVariable).
			char v[32] = {};
			if (GetEnvironmentVariableA("VP_TEST_ENTRANCE_ONCE_FALLBACK_EVERY", v, sizeof(v)) > 0)   // strict (bug hunt 39 #7)
				entranceOnceForcedEvery = static_cast<unsigned>(VpDiagnostics::StrictNumber(v, 0.0, 0.0, 1.0e6));
		}
		return entranceOnceForcedEvery > 0 && (++entranceOnceForcedCount % entranceOnceForcedEvery) == 0;
	}

	namespace
	{
		bool SamePlanes(const pl_frame& a, const pl_frame& b)
		{
			if (a.num_planes != b.num_planes)
				return false;
			for (int p = 0; p < a.num_planes; ++p)
				if (a.planes[p].texture != b.planes[p].texture)
					return false;
			return true;
		}
	}

	// The ring's own copy of a processed picture (a plain copy pass per plane, exact for the
	// 16-bit and float planes the stages write).
	bool Segment::CopyEntrance(const pl_frame& in, OwnedEntrance& out)
	{
		const pl_dispatch dispatch = host.Dispatch();
		const pl_gpu gpu = host.Gpu();
		if (!gpu || !dispatch || in.num_planes <= 0 || in.num_planes > 4)
			return false;
		if (entranceRingOwnerGpu && entranceRingOwnerGpu != gpu)
			return false;
		entranceRingOwnerGpu = gpu;
		out.frame = in;
		for (int p = 0; p < in.num_planes; ++p)
		{
			const pl_tex src = in.planes[p].texture;
			if (!src || !src->params.format || !src->params.sampleable || !(src->params.format->caps & PL_FMT_CAP_RENDERABLE))
				return false;
			bool shared = false;
			for (int q = 0; q < p; ++q)
				if (in.planes[q].texture == src)
				{
					out.frame.planes[p].texture = out.frame.planes[q].texture;
					shared = true;
				}
			if (shared)
				continue;
			pl_tex_params tp{};
			tp.w = src->params.w;
			tp.h = src->params.h;
			tp.format = src->params.format;
			tp.sampleable = true;
			tp.renderable = true;
			tp.storable = (src->params.format->caps & PL_FMT_CAP_STORABLE) != 0;
			tp.blit_src = (src->params.format->caps & PL_FMT_CAP_BLITTABLE) != 0;
			if (!pl_tex_recreate(gpu, &out.tex[p], &tp))
				return false;
			pl_shader sh = pl_dispatch_begin(dispatch);
			if (!sh)
				return false;
			pl_sample_src sample{};
			sample.tex = src;
			sample.components = src->params.format->num_components;
			if (!pl_shader_sample_direct(sh, &sample))
			{
				pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			pl_dispatch_params dp{};
			dp.shader = &sh;
			dp.target = out.tex[p];
			if (!pl_dispatch_finish(dispatch, &dp))
				return false;
			out.frame.planes[p].texture = out.tex[p];
		}
		return true;
	}

	bool Segment::StoreOwned(uint64_t sequence, uint64_t key, Role role, const pl_frame& raw, const pl_frame& result)
	{
		const bool isIdentity = SamePlanes(raw, result);
		const pl_gpu gpu = host.Gpu();
		if (entranceRingOwnerGpu && entranceRingOwnerGpu != gpu)
		{
			// SCO-S-3: ring textures belong to another pl_gpu that may already be destroyed; forget without dereferencing it.
			ReleaseRing(nullptr);
		}
		OwnedEntrance& entry = entranceRing.Claim(sequence, key, role);
		entry.identity = isIdentity;
		entry.rawCrop = raw.crop;
		entry.rawW = raw.planes[0].texture ? raw.planes[0].texture->params.w : 0;
		entry.rawH = raw.planes[0].texture ? raw.planes[0].texture->params.h : 0;
		if (entry.identity)
			entry.frame = result;
		else if (!CopyEntrance(result, entry))
		{
			OnceFallback("cannot copy the processed picture");
			return false;
		}
		entranceRing.Commit();
		// The ring's memory, logged when it changes (3 pictures at the processing size).
		size_t bytes = 0;
		entranceRing.ForEachPayload([&](OwnedEntrance& e)
			{
				for (pl_tex t : e.tex)
					if (t && t->params.format) bytes += static_cast<size_t>(t->params.w) * static_cast<size_t>(t->params.h) * t->params.format->texel_size;
			});
		if (bytes != entranceRingBytesLogged)
		{
			entranceRingBytesLogged = bytes;
			DebugLog::Log("Entrance once (B3): ring of processed pictures %.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
		}
		return true;
	}

	void Segment::ReleaseRing(pl_gpu gpu)
	{
		if (entranceRingGen)
			entranceRingGen->fetch_add(1u, std::memory_order_acq_rel);
		const bool sameGpu = gpu != nullptr && (entranceRingOwnerGpu == nullptr || entranceRingOwnerGpu == gpu);
		entranceRing.ForEachPayload([&](OwnedEntrance& e)
			{
				for (pl_tex& t : e.tex)
				{
					if (t && sameGpu) pl_tex_destroy(gpu, &t);
					t = nullptr;
				}
				e = OwnedEntrance{};
			});
		entranceRingOwnerGpu = nullptr;
		entranceRing.Invalidate();
		entranceRingBytesLogged = 0;
	}

	// The processed A of `sequence`: its entrance result drawn as itself (the stateful stages -
	// the debander's hold, the detail history - advanced on it once), from the ring.
	const OwnedEntrance* Segment::ProcessedA(const pl_frame& rawA, uint64_t sequence, uint64_t nextSequence, const pl_frame* image)
	{
		const uint64_t key = RingKey(rawA);
		if (const OwnedEntrance* hit = entranceRing.Find(sequence, key, Role::A))
		{
			++entranceOnceReused;
			return hit;
		}
		StageRun run;
		run.path = Path::Main;
		run.factorX = rebaseFactorX();
		run.factorY = rebaseFactor();
		run.sequence = sequence;
		run.pictureSequence = sequence;
		run.source = &rawA;
		run.nextSequence = nextSequence;
		run.image = image;
		run.aFrame = rawA;
		pl_frame frame = rawA;
		RunMain(run, frame);   // stores A in the ring (B3 on)
		return entranceRing.Find(sequence, key, Role::A);
	}

	void Segment::BindHost(const void* hostPtr)
	{
		if (hostPtr == nullptr)
			return;
		if (b.slots && b.slots->OriginalPathway())
		{
			VpRebase::OwnerFills::SetEntranceAheadActive(hostPtr, false);
			return;
		}
		VpRebase::OwnerFills::SetEntranceAheadActive(hostPtr, Once());
		if (p6RunnerHost == hostPtr)
			return;
		if (p6RunnerHost != nullptr)
		{
			VpRebase::OwnerFills::ClearEntranceRunner(p6RunnerHost);
			VpRebase::OwnerFills::SetEntranceAheadActive(p6RunnerHost, false);
		}
		p6RunnerHost = hostPtr;
		VpRebase::OwnerFills::SetEntranceRunner(hostPtr,
			[this](const VpRebase::OwnerFills::EntranceAheadRunRequest& req, VpRebase::OwnerFills::EntranceAheadRunResult& out) -> bool
			{
				pl_frame frameB{};
				if (p6ActiveRawB != nullptr)
				{
					frameB = *p6ActiveRawB;
					// H-01: genuinely bind the skeleton-acquired P13 textures into frameB.
					if (req.lumaTex != nullptr && frameB.num_planes > 0)
						frameB.planes[0].texture = static_cast<pl_tex>(req.lumaTex);
					if (req.chromaTex != nullptr && frameB.num_planes > 1)
						frameB.planes[1].texture = static_cast<pl_tex>(req.chromaTex);
				}
				else
				{
					// H-01: standalone Acquire(kP6EntranceAhead) reconstructs the full pl_frame from
					// SourcePlanes::Find so RingKey(frameB, fx, fy) == RingKey(rawB, fx, fy) identically
					// (0 duplicate GPU compute when ProcessedB runs afterwards).
					const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> offeredB =
						Vpv::Capture::SourcePlanes::Find(req.host, req.seq);
					const Vpv::Capture::SourcePlaneSet* const p13Chroma =
						static_cast<const Vpv::Capture::SourcePlaneSet*>(req.chromaFacts);
					const Vpv::Capture::SourcePlaneSet* const p13Luma =
						static_cast<const Vpv::Capture::SourcePlaneSet*>(req.lumaFacts);
					const Vpv::Capture::SourcePlaneSet* const factsB = offeredB ? offeredB.get()
						: ((p13Chroma && p13Chroma->planes >= 2) ? p13Chroma : p13Luma);
					frameB.num_planes = (factsB && factsB->planes >= 2) ? (factsB->planes < 4 ? factsB->planes : 4) : 2;
					frameB.planes[0].texture = static_cast<pl_tex>(req.lumaTex);
					frameB.planes[0].components = (factsB && factsB->components[0] > 0) ? factsB->components[0] : 1;
					frameB.planes[1].texture = static_cast<pl_tex>(req.chromaTex);
					frameB.planes[1].components = (factsB && factsB->components[1] > 0)
						? factsB->components[1]
						: ((p13Chroma && p13Chroma->components[1] > 0) ? p13Chroma->components[1] : 2);
					if (factsB)
					{
						for (int p = 0; p < frameB.num_planes; ++p)
						{
							const Vpv::Capture::SourcePlaneSet* const planeFacts =
								(p == 1 && !offeredB && p13Chroma && p13Chroma->planes >= 2) ? p13Chroma : factsB;
							if (p >= 2)
							{
								frameB.planes[p].texture = planeFacts->tex[size_t(p)];
								frameB.planes[p].components = planeFacts->components[size_t(p)];
							}
							frameB.planes[p].shift_x = planeFacts->shiftX[size_t(p)];
							frameB.planes[p].shift_y = planeFacts->shiftY[size_t(p)];
							frameB.planes[p].flipped = planeFacts->flipped[size_t(p)];
							for (int c = 0; c < 4; ++c)
								frameB.planes[p].component_mapping[c] = planeFacts->componentMapping[size_t(p)][size_t(c)];
						}
						frameB.repr = factsB->repr;
						frameB.color = factsB->color;
						frameB.crop = factsB->crop;
					}
					else
					{
						frameB.planes[0].component_mapping[0] = 0;
						frameB.planes[0].component_mapping[1] = PL_CHANNEL_NONE;
						frameB.planes[0].component_mapping[2] = PL_CHANNEL_NONE;
						frameB.planes[0].component_mapping[3] = PL_CHANNEL_NONE;
						frameB.planes[1].component_mapping[0] = 1;
						frameB.planes[1].component_mapping[1] = 2;
						frameB.planes[1].component_mapping[2] = PL_CHANNEL_NONE;
						frameB.planes[1].component_mapping[3] = PL_CHANNEL_NONE;
					}
				}
				const uint64_t aSeq = p6ActiveASeq != 0 ? p6ActiveASeq : req.aSequence;
				const OwnedEntrance* owned = ComputeProcessedB(frameB, req.seq, aSeq, &req.decision, &req.acquireP3);
				if (!owned)
				{
					out.declineReason = "p6: entrance stage compute failed";
					return false;
				}
				const pl_frame drawn = OwnedFrame(*owned, frameB);
				out.ownedEntrance = owned;
				out.outLumaTex = const_cast<void*>(static_cast<const void*>(drawn.planes[0].texture));
				out.outChromaTex = const_cast<void*>(static_cast<const void*>(drawn.planes[1].texture));
				out.width = drawn.planes[0].texture ? uint32_t(drawn.planes[0].texture->params.w) : 0u;
				out.height = drawn.planes[0].texture ? uint32_t(drawn.planes[0].texture->params.h) : 0u;
				out.identity = owned->identity;
				out.ringGen = entranceRingGen ? entranceRingGen->load(std::memory_order_acquire) : 0u;
				out.liveRingGen = entranceRingGen;
				return out.outLumaTex != nullptr;
			},
			[hostPtr](uint64_t seq, std::string& declineReason) -> bool
			{
				const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> setB =
					Vpv::Capture::SourcePlanes::Find(hostPtr, seq);
				if (setB != nullptr)
				{
					if (setB->rgb)
					{
						declineReason = "p6: RGB source not supported for entrance ahead";
						return false;
					}
					if (setB->planes < 2 || setB->tex[0] == nullptr || setB->tex[1] == nullptr)
					{
						declineReason = "p6: source has fewer than 2 planes";
						return false;
					}
				}
				return true;
			});
	}

	// The processed B (the next source frame) ahead of its own draw: routed through Acquire(kP6EntranceAhead)
	// backed in-place by entranceRing (0 extra VRAM, 0 duplicate compute; P-10 / W6-3d).
	const OwnedEntrance* Segment::ProcessedB(const pl_frame& rawB, uint64_t nextSequence, uint64_t aSequence)
	{
		if (nextSequence == 0)
		{
			OnceFallback("no next frame known");
			return nullptr;
		}
		const bool twoPlaneYuv = rawB.num_planes == 2 && rawB.planes[0].texture != nullptr
			&& rawB.planes[1].texture != nullptr && rawB.repr.sys != PL_COLOR_SYSTEM_RGB;
		const Vpv::Hub::CurrentFrame cf = Vpv::Hub::ThisThreadFrame();
		VpSkeleton::SkeletonMemo* memo = (cf.Valid() && !b.slots->OriginalPathway() && twoPlaneYuv)
			? Vpv::Skeleton::MemoForHost(cf.host, nextSequence).memo.get() : nullptr;
		// W6-CARBON HIGH-01: acquire ahead kP0RebaseDecision(nextSequence) BEFORE computing RingKey so cache lookups
		// and fallback paths honor B's own (fx, fy, kernel) instead of Frame A's live rebase settings.
		VpRebase::Decision p0Dec{};
		bool haveP0 = false;
		if (memo != nullptr && memo->WouldAdmitAhead(VpSkeleton::kP0RebaseDecision, nextSequence))
		{
			const VpSkeleton::AcquireResult rP0 = memo->Acquire(VpSkeleton::kP0RebaseDecision, nextSequence, VpSkeleton::AcquireForm::Cpu);
			if (rP0.Ok() && VpRebase::OwnerFills::DecisionOf(rP0, p0Dec))
				haveP0 = true;
		}
		const VpRebase::Decision* p0Ptr = haveP0 ? &p0Dec : nullptr;
		const double fx = p0Ptr ? p0Ptr->axis[VpRebase::kH].factor : rebaseFactorX();
		const double fy = p0Ptr ? p0Ptr->axis[VpRebase::kV].factor : rebaseFactor();
		const int kern = p0Ptr ? p0Ptr->kernel : (b.sourceRebase ? b.sourceRebase->Kernel() : -1);
		const uint64_t key = RingKeyFor(rawB, fx, fy, kern);
		// B already processed as its own A (ahead, or stateless).
		if (const OwnedEntrance* hit = entranceRing.Find(nextSequence, key, Role::A))
		{
			++entranceOnceReused;
			return hit;
		}
		if (memo != nullptr)
		{
			BindHost(cf.host);
			// Bridge B's luma + chroma planes into kP13SourceRing (0 extra VRAM) if not already offered by EntranceHostMembers.inl.
			{
				const auto existingB = Vpv::Capture::SourcePlanes::Find(cf.host, nextSequence);
				if ((!existingB || existingB->generation < 0) && rawB.planes[0].texture != nullptr)
					OfferBPlanes(cf.host, nextSequence, 0, rawB);
			}
			// B-04: during the 1.0 s LowestLeadSample startup warm-up, the sealed queue window may not yet admit
			// nextSequence > lastSeal_. Probe admission read-only before Acquire so we never poison lastCause_ with
			// false NotQueued / NotPlannedAhead "Fallbacks engaged" entries, and record any warm-up bypass visibly.
			if (!memo->WouldAdmitAhead(VpSkeleton::kP6EntranceAhead, nextSequence)
				|| !memo->WouldAdmitAhead(VpSkeleton::kP0RebaseDecision, nextSequence))
			{
				if (++entranceP6WarmupBypasses == 1)
					DebugLog::Log("Entrance once (P6): queue window warm-up not yet admitting ahead frame %llu; computing in-place until lead settles",
						static_cast<unsigned long long>(nextSequence));
				return ComputeProcessedB(rawB, nextSequence, aSequence, p0Ptr);
			}

			struct ActiveRawBScope
			{
				const pl_frame*& slotRaw;
				uint64_t& slotASeq;
				const pl_frame* prevRaw;
				uint64_t prevASeq;
				ActiveRawBScope(const pl_frame*& sr, uint64_t& sa, const pl_frame* nextRaw, uint64_t nextASeq)
					: slotRaw(sr), slotASeq(sa), prevRaw(sr), prevASeq(sa)
				{
					slotRaw = nextRaw;
					slotASeq = nextASeq;
				}
				~ActiveRawBScope()
				{
					slotRaw = prevRaw;
					slotASeq = prevASeq;
				}
			} rawBScope(p6ActiveRawB, p6ActiveASeq, &rawB, aSequence);

			const VpSkeleton::AcquireResult rP6 = memo->Acquire(VpSkeleton::kP6EntranceAhead, nextSequence, VpSkeleton::AcquireForm::Gpu);
			if (rP6.Ok())
			{
				// M-02: OwnedEntranceOf verifies liveRingGen == ringGen; null means Invalidate()/ReleaseRing() ran
				// mid-frame after P6 was memoized, so recompute safely rather than dereferencing a stale entry.
				if (const OwnedEntrance* owned = static_cast<const OwnedEntrance*>(VpRebase::OwnerFills::OwnedEntranceOf(rP6)))
					return owned;
				return ComputeProcessedB(rawB, nextSequence, aSequence, p0Ptr);
			}
			// Standalone / un-windowed path: fall back directly to ComputeProcessedB only when the memo has no P6 fill or has not planned N+1 ahead.
			if (rP6.cause != VpSkeleton::AcquireCause::NoOwnerFill
				&& rP6.cause != VpSkeleton::AcquireCause::NotPlannedAhead
				&& rP6.cause != VpSkeleton::AcquireCause::NotQueued)
			{
				OnceFallback("P6 acquire: " + std::string(VpSkeleton::Token(rP6.cause)));
				return nullptr;
			}
		}
		return ComputeProcessedB(rawB, nextSequence, aSequence, p0Ptr);
	}

	const OwnedEntrance* Segment::ComputeProcessedB(const pl_frame& rawB, uint64_t nextSequence, uint64_t aSequence,
		const VpRebase::Decision* p0Decision, const std::function<void*(uint64_t)>* acquireP3)
	{
		const double fx = p0Decision ? p0Decision->axis[VpRebase::kH].factor : rebaseFactorX();
		const double fy = p0Decision ? p0Decision->axis[VpRebase::kV].factor : rebaseFactor();
		const bool hasKernel = p0Decision != nullptr;
		const int kern = hasKernel ? p0Decision->kernel : (b.sourceRebase ? b.sourceRebase->Kernel() : -1);
		const uint64_t key = RingKeyFor(rawB, fx, fy, kern);
		if (const OwnedEntrance* hit = entranceRing.Find(nextSequence, key, Role::A))
		{
			++entranceOnceReused;
			return hit;
		}
		const bool stateless = StatelessNow();
		if (!stateless)
		{
			// (i) Stateful stages (the debander's hold, the detail history): B is processed exactly
			// as its own draw will process it - with B's own vector field, estimated ahead (B, C)
			// while A's consumers read the snapshot of (A, B) - and kept as B's A: exact continuity
			// at the source-frame boundary.
			std::string why;
			if (host.FieldAhead(aSequence, nextSequence, why))
			{
				const OwnedEntrance* bA = ProcessBAsA(rawB, nextSequence, key, fx, fy, hasKernel, kern, acquireP3);
				if (bA)
					entranceOnceBAsAFor = aSequence;
				return bA;
			}
			// (ii) The fallback, visible: B per picture (A's decisions as a repeat, never advancing).
			OnceFallback("B's vectors not ready ahead (" + why + "); B per picture");
		}
		const Role role = stateless ? Role::A : Role::B;
		if (!stateless)
			if (const OwnedEntrance* hit = entranceRing.Find(nextSequence, key, role))
			{
				++entranceOnceReused;
				return hit;
			}
		StageRun run;
		run.path = Path::Extra;
		run.factorX = fx;
		run.factorY = fy;
		run.hasKernelOverride = hasKernel;
		run.kernelOverride = kern;
		run.sequence = aSequence;           // the detail stages apply A's decision (a repeat, never advancing)
		run.pictureSequence = nextSequence; // C2 H-1 / HIGH #3: frame B's pixels receive frame B's Route4k terms
		pl_frame frame = rawB;
		RunStages(run, frame);      // moves entranceGeneration: the plain cache is not reused after it
		++entranceOnceB;
		LogCounters();
		if (!StoreOwned(nextSequence, key, role, rawB, frame))
			return nullptr;
		return entranceRing.Find(nextSequence, key, role);
	}

	// B through the main (stateful) path as its own A: B's field and sequence in the stages'
	// parameters (the readings stay A's: a one-frame lag of the bitrate/level readings), the hold
	// and the history advanced on B once. Kept as B's A in the ring.
	const OwnedEntrance* Segment::ProcessBAsA(const pl_frame& rawB, uint64_t bSequence, uint64_t key,
		double fx, double fy, bool hasKernelOverride, int kernelOverride, const std::function<void*(uint64_t)>* acquireP3)
	{
		VpDebander::Params& vpDebandParams = *b.vpDebandParams;
		DetailPulse::Params& detailPulseParams = *b.detailPulseParams;
		TextureRestore::Params& textureRestoreParams = *b.textureRestoreParams;
		const VpDebander::Params savedDeband = vpDebandParams;
		const DetailPulse::Params savedPulse = detailPulseParams;
		const TextureRestore::Params savedRestore = textureRestoreParams;
		Host::Field bField = host.FieldOf(bSequence);
		// H-02: acquire optional kP3AnalysisField on the frame's memo (unkeyed Gpu form).
		// Shares the same memo slot with CoreSegments.inl:1192 (sourceSequence, when FieldOf misses)
		// and EntranceSegment.cpp:2220 (ScalingRoute4k, termSeq when run.path != Path::Extra && motionEnabled).
		if (!bField.field && acquireP3 && *acquireP3)
		{
			if (pl_tex p3Tex = static_cast<pl_tex>((*acquireP3)(bSequence)))
			{
				bField.field = p3Tex;
				bField.grainError = nullptr;
			}
		}
		const Vpv::Hub::CurrentFrame cf = Vpv::Hub::ThisThreadFrame();
		VpSkeleton::SkeletonMemo* bMemo = cf.Valid() ? Vpv::Skeleton::MemoForHost(cf.host, bSequence).memo.get() : nullptr;
		// F34 M5: offer and decide/latch early frame B (t+1) with B's own window BEFORE its first reader runs,
		// so between-frame pictures never pre-latch Single and throw away multi-frame work when B becomes A.
		if (bMemo != nullptr)
		{
			const GrainSplit::Gpu::PreOfferFrameFn preOffer =
				GrainSplit::Gpu::PreOfferFrameHook().load(std::memory_order_acquire);
			if (preOffer != nullptr)
				preOffer(cf.host, rawB, bSequence);
			(void)GrainSplit::Gpu::FrameSplitFormOf(*bMemo, bSequence);
		}
		// W6-CARBON HIGH-01: rescale stateful repair parameters to B's own rebase (fx, fy) and restart plane-sized
		// temporal histories when B's factors diverge from A's so motion vectors and histories match B's plane size.
		const bool factorDiverged = (fx != rebaseFactorX() || fy != rebaseFactor());
		if (factorDiverged)
		{
			const int rawH = (rawB.num_planes > 0 && rawB.planes[0].texture) ? rawB.planes[0].texture->params.h : 0;
			const double safeFx = fx > 0.0 ? fx : 1.0;
			const double safeFy = fy > 0.0 ? fy : 1.0;
			const double planeLines = rawH > 0 ? static_cast<double>(rawH) * safeFy : detailPulseParams.planeLines;
			if (planeLines > 0.0)
			{
				vpDebandParams.radiusScale = planeLines / 1080.0;
				detailPulseParams.planeLines = planeLines;
				textureRestoreParams.planeLines = planeLines;
			}
			vpDebandParams.fieldScale = 1.0 / safeFy;
			vpDebandParams.fieldScaleX = 1.0 / safeFx;
			detailPulseParams.fieldScale = 1.0 / safeFy;
			detailPulseParams.fieldScaleX = 1.0 / safeFx;
			textureRestoreParams.fieldScale = 1.0 / safeFy;
			textureRestoreParams.fieldScaleX = 1.0 / safeFx;
			if (b.debander) b.debander->ForgetHold();
			if (b.detailPulse) b.detailPulse->Forget();
			if (b.textureRestore) b.textureRestore->Forget();
			if (b.tdHost) b.tdHost->ForgetHistory();
		}
		vpDebandParams.field = bField.field;
		vpDebandParams.grainError = bField.grainError;
		vpDebandParams.sequence = bSequence;
		vpDebandParams.memo = bMemo;
		detailPulseParams.field = bField.field;
		detailPulseParams.sequence = bSequence;
		detailPulseParams.memo = bMemo;
		detailPulseParams.vectorVeto = savedPulse.vectorVeto && bMemo != nullptr;
		textureRestoreParams.field = bField.field;
		textureRestoreParams.sequence = bSequence;
		textureRestoreParams.memo = bMemo;
		textureRestoreParams.vectorVeto = savedRestore.vectorVeto && bMemo != nullptr;
		StageRun run;
		run.path = Path::Main;
		run.factorX = fx;
		run.factorY = fy;
		run.hasKernelOverride = hasKernelOverride;
		run.kernelOverride = kernelOverride;
		run.sequence = bSequence;
		run.pictureSequence = bSequence;
		run.source = &rawB;
		run.nextSequence = 0;   // the detail look-ahead (optional) is not taken ahead
		run.image = &rawB;
		run.aFrame = rawB;
		pl_frame frame = rawB;
		RunStages(run, frame);
		++entranceGeneration;   // the modules' slot-0 textures now hold B: the plain cache must not reuse A's
		vpDebandParams = savedDeband;
		detailPulseParams = savedPulse;
		textureRestoreParams = savedRestore;
		++entranceOnceB;
		LogCounters();
		if (!StoreOwned(bSequence, key, Role::A, rawB, frame))
			return nullptr;
		return entranceRing.Find(bSequence, key, Role::A);
	}

	// ---- the stages ----------------------------------------------------------------------------

	// scaling.rebase
	void Segment::Rebase(StageRun& run, pl_frame& frame)
	{
		if (b.sourceRebase)
			b.sourceRebase->SetActivePicture(rebaseActivePicturePx);
		SourceRebase::Module& sourceRebase = *b.sourceRebase;
		auto applyRebase = [&](pl_gpu gpu, pl_dispatch dispatch, const pl_frame& src, pl_frame& dst, int slot) {
			VpRebase::OwnerFills::NoteRebaseApply(p6RunnerHost, slot);   // the slot's textures are overwritten (D1 stamp)
			return run.hasKernelOverride
				? sourceRebase.ApplyWithKernel(gpu, dispatch, src, run.factorX, run.factorY, run.kernelOverride, dst, slot)
				: sourceRebase.Apply(gpu, dispatch, src, run.factorX, run.factorY, dst, slot);
		};
		if (run.path == Path::Main)
		{
			if (run.factorY < 1.0 || run.factorX < 1.0)
			{
				const pl_dispatch dispatch = host.Dispatch();
				pl_frame rebased{};
				bool mainRebased = false;
				// The picture being drawn (a Stage B picture between frames, or A).
				if (applyRebase(host.Gpu(), dispatch, frame, rebased, 0))
				{
					frame = rebased;
					mainRebased = true;
					if (sourceRebase.FormatNote() != rebaseFormatNoteLogged)
					{
						rebaseFormatNoteLogged = sourceRebase.FormatNote();
						DebugLog::Log("Re-base: %s", rebaseFormatNoteLogged.c_str());
						// A float (fp16) intermediate instead of r16 keeps ~11 bits near white: visible.
						if (rebaseFormatNoteLogged.empty())
							host.ReleaseFallback("re-base precision");
						else
							host.EngageFallback("re-base precision", rebaseFormatNoteLogged);
					}
				}
				else if (sourceRebase.Failures() == 1)
					DebugLog::Log("Re-base failed (%s); the native frame is rendered", sourceRebase.LastError().c_str());
				// A itself, for the hold and the history (its own slot).
				if (run.aNeeded && run.aReady)
				{
					pl_frame rebasedA{};
					run.aReady = applyRebase(host.Gpu(), dispatch, run.aFrame, rebasedA, 1);
					if (run.aReady) run.aFrame = rebasedA;
				}
				// CF-D D1: the re-based planes of the source frame `run.sequence` as kRebasedPlanes (views of the textures just made; no compute),
				// one picture per key: A's own planes when a picture between frames is drawn (the grain products of a sequence are A's, as the
				// lane's are), else the picture drawn.
				if (mainRebased)
				{
					const bool fromA = run.phasePicture && run.aNeeded && run.aReady;
					VpRebase::OwnerFills::PublishRebasedPlanes(p6RunnerHost, run.sequence, fromA ? run.aFrame : frame, fromA ? 1 : 0,
						entranceGeneration);
				}
			}
			else if (!rebaseFormatNoteLogged.empty())
			{
				// No re-base on this picture: its float-intermediate note no longer applies (finding R1).
				rebaseFormatNoteLogged.clear();
				host.ReleaseFallback("re-base precision");
			}
			return;
		}
		if (run.path == Path::Extra)
		{
			// Stage 12: an extra shows the same re-based source as the main frame.
			if (run.factorY < 1.0 || run.factorX < 1.0)
			{
				const pl_dispatch dispatch = host.Dispatch();
				pl_frame rebased{};
				if (applyRebase(host.Gpu(), dispatch, frame, rebased, 1))
				{
					frame = rebased;
					VpRebase::OwnerFills::PublishRebasedPlanes(p6RunnerHost, run.pictureSequence, frame, 1, entranceGeneration);
				}
				else
				{
					// Silent-fallbacks: the extra renders native; same id as RebasePaused (released with the pause).
					const FallbackCatalog::Decision d = FallbackCatalog::RebaseExtraNative(sourceRebase.LastError());
					host.EngageFallback(d.id, d.reason);
				}
			}
			return;
		}
		// The crossfade's path being left, at the factors faded from.
		if (run.factorY < 1.0 || run.factorX < 1.0)
		{
			const pl_dispatch dispatch = host.Dispatch();
			pl_frame rebasedFrom{};
			run.ready = applyRebase(host.Gpu(), dispatch, frame, rebasedFrom, SourceRebase::Module::kSlotCrossfade);
			if (run.ready)
			{
				frame = rebasedFrom;
				VpRebase::OwnerFills::PublishRebasedPlanes(p6RunnerHost, run.pictureSequence, frame,
					SourceRebase::Module::kSlotCrossfade, entranceGeneration);
			}
		}
	}

	// repair.deband (Stage 12 §2b/§2d: VP's debander at source resolution)
	void Segment::Deband(StageRun& run, pl_frame& frame)
	{
		if (!(debandThreshold() > 0.0))
		{
			host.ReleaseFallback("product.debander");
			host.ReleaseFallback("product.debander.crop");
			host.ReleaseFallback("product.debander.extra");
			host.ReleaseFallback("deband.grain_products_missing");
			return;
		}
		VpDebander::Module& debander = *b.debander;
		const VpDebander::Params& vpDebandParams = *b.vpDebandParams;
		const pl_dispatch dispatch = host.Dispatch();
		const pl_gpu gpu = host.Gpu();
		auto logDebandFailure = [&]()
		{
			if (debander.LastError() != debandFailLogged)
			{
				DebugLog::Log("VP deband failed (%s; %llu failures so far); the frame is rendered without it",
					debander.LastError().c_str(), debander.Failures());
				debandFailLogged = debander.LastError();
			}
		};
		auto syncDebandProductFallback = [&](const char* productId, bool syncGrainMissing, bool extraScope)
		{
			const std::string pWhy = extraScope ? debander.ExtraProductFallbackReason() : debander.ProductFallbackReason();
			if (!pWhy.empty())
			{
				const FallbackCatalog::Decision pd = FallbackCatalog::ProductFallback(productId, pWhy);
				host.EngageFallback(pd.id, pd.reason);
			}
			else
				host.ReleaseFallback(productId);
			if (!syncGrainMissing)
				return;
			// CF-D A: a plane returned unchanged for want of the shared grain products is shown (released by the next fully served Apply).
			const FallbackCatalog::Decision gd = FallbackCatalog::DebandGrainProductsMissing(debander.GrainProductsMissingReason());
			if (gd.engaged)
				host.EngageFallback(gd.id, gd.reason);
			else
				host.ReleaseFallback(gd.id);
		};
		// M3: the crop success line is on the status line (VP deband); only missing crop bands engage the fallback.
		auto syncDebandCropNote = [&]()
		{
			const std::string& cropNote = debander.LastCropProductNote();
			if (debander.LastCropBandsMissing() && !cropNote.empty())
			{
				const FallbackCatalog::Decision cd = FallbackCatalog::ProductFallback("product.debander.crop", cropNote);
				host.EngageFallback(cd.id, cd.reason);
			}
			else
				host.ReleaseFallback("product.debander.crop");
		};
		if (run.path == Path::Main)
		{
			// (6) The hold (slot 0) advances once per source frame on A itself, even when every
			// refresh of the frame shows a picture between frames: A's first draw. Hunt 3 F5: A's
			// debanded picture (the hold's draw) is also the picture the detail stages' history
			// advances on, so the history has one domain (debanded).
			if (run.phasePicture && !run.cadenceRepeat && run.aNeeded && run.aReady)
			{
				pl_frame heldA{};
				if (debander.Apply(gpu, dispatch, run.aFrame, vpDebandParams, heldA, 0, VpDebander::Module::StatusScope::Main))
				{
					run.aFrame = heldA;
					run.debandRanA = true;
				}
				else
					logDebandFailure();
			}
			// A picture between frames decides per picture (slot 1, no hold along A's field),
			// while still owning main-path status latches.
			VpDebander::Params phaseParams = vpDebandParams;
			if (run.phasePicture) { phaseParams.field = nullptr; phaseParams.grainError = nullptr; }
			pl_frame debanded{};
			if (debander.Apply(gpu, dispatch, frame, run.phasePicture ? phaseParams : vpDebandParams, debanded,
				run.phasePicture ? 1 : 0, VpDebander::Module::StatusScope::Main))
			{
				frame = debanded;
				run.debandRan = true;
				syncDebandProductFallback("product.debander", true, false);
				syncDebandCropNote();
			}
			else
			{
				logDebandFailure();
				host.ReleaseFallback("product.debander");
				host.ReleaseFallback("product.debander.crop");
			}
			return;
		}
		VpDebander::Params p = vpDebandParams;
		p.field = nullptr;
		p.grainError = nullptr;
		pl_frame debanded{};
		if (run.path == Path::Extra)
		{
			// The same debander per frame on an extra, on B's own products: the extra's pixels are B's
			// (run.pictureSequence), so P10/P11/P12/kEdgeMap/kBandMemo are acquired for B, never A's (DB-2).
			const Vpv::Hub::CurrentFrame cf = Vpv::Hub::ThisThreadFrame();
			p.sequence = run.pictureSequence;
			p.memo = cf.Valid() ? Vpv::Skeleton::MemoForHost(cf.host, run.pictureSequence).memo.get() : nullptr;
			if (run.factorX != rebaseFactorX() || run.factorY != rebaseFactor())
			{
				const double safeFx = run.factorX > 0.0 ? run.factorX : 1.0;
				const double safeFy = run.factorY > 0.0 ? run.factorY : 1.0;
				const double ratio = rebaseFactor() > 0.0 ? safeFy / rebaseFactor() : 1.0;
				p.radiusScale = vpDebandParams.radiusScale * ratio;
				p.fieldScale = 1.0 / safeFy;
				p.fieldScaleX = 1.0 / safeFx;
			}
			if (debander.Apply(gpu, dispatch, frame, p, debanded, 1, VpDebander::Module::StatusScope::Extra))
			{
				frame = debanded;
				run.debandRan = true;
				syncDebandProductFallback("product.debander.extra", false, true);
			}
			else
			{
				logDebandFailure();
				host.ReleaseFallback("product.debander.extra");
			}
			return;
		}
		// Hunt 3 (crossfade lead): the path being left keeps VP's debander (its crossfade slot),
		// at its own geometry (both radiusScale and fieldScale/fieldScaleX from run's own factors).
		const double safeFx = run.factorX > 0.0 ? run.factorX : 1.0;
		const double safeFy = run.factorY > 0.0 ? run.factorY : 1.0;
		const double ratio = rebaseFactor() > 0.0 ? safeFy / rebaseFactor() : 1.0;
		p.radiusScale = vpDebandParams.radiusScale * ratio;
		p.fieldScale = 1.0 / safeFy;
		p.fieldScaleX = 1.0 / safeFx;
		if (debander.Apply(gpu, dispatch, frame, p, debanded, VpDebander::Module::kSlotCrossfade, VpDebander::Module::StatusScope::None))
		{
			frame = debanded;
			run.debandRan = true;
		}
		else
			logDebandFailure();
	}

	// repair.temporal_detail (Stage 4): live TD v2 luma + lean chroma + H4 late-carry picture pass at order 75 (pre-deband).
	void Segment::TemporalDetail(StageRun& run, pl_frame& frame)
	{
		if (b.tdHost == nullptr || slots().OriginalPathway() || !slots().Runs(Id::RepairTemporalDetail))
			return;
		const pl_gpu gpu = host.Gpu();
		const pl_dispatch dispatch = host.Dispatch();
		if (!gpu || !dispatch)
			return;
		auto syncFb = [this](const FallbackCatalog::Decision& d)
		{
			if (d.id.empty())
				return;
			if (d.engaged)
				host.EngageFallback(d.id, d.reason);
			else
				host.ReleaseFallback(d.id);
		};
		if (run.path == Path::Main)
		{
			if (run.phasePicture && !run.cadenceRepeat && run.aNeeded && run.aReady)
			{
				if (!b.tdHost->HasProcessedMainHistory(run.sequence))
				{
					pl_frame tdA{};
					if (b.tdHost->ApplyEntrancePicturePass(
						gpu, dispatch, run.aFrame, tdA, run.sequence, run.factorX, run.factorY, 0, false, false, syncFb))
					{
						run.aFrame = tdA;
					}
				}
				else
				{
					pl_frame cachedA = run.aFrame;
					if (b.tdHost->TryBindCachedMainOutput(run.sequence, cachedA))
						run.aFrame = cachedA;
				}
			}
			pl_frame tdMain{};
			if (b.tdHost->ApplyEntrancePicturePass(
				gpu, dispatch, frame, tdMain, run.sequence, run.factorX, run.factorY,
				run.phasePicture ? 1 : 0, run.cadenceRepeat, run.phasePicture, syncFb))
			{
				frame = tdMain;
			}
			return;
		}
		pl_frame tdAux{};
		const int auxSlot = (run.path == Path::Extra) ? 1 : 2;
		if (b.tdHost->ApplyEntrancePicturePass(
			gpu, dispatch, frame, tdAux, run.pictureSequence, run.factorX, run.factorY, auxSlot, false, true, syncFb))
		{
			frame = tdAux;
		}
	}

	// repair.texture_restore: detail_pulse_stabilise, then texture_restore (docs/VP-detail-restore.md).
	// Never while smooth motion / deinterlacing runs (those flags are false then).
	void Segment::Detail(StageRun& run, pl_frame& frame)
	{
		// W23-IR-B1: always release inactive stage FallbackCatalog entries BEFORE early-returning.
		if (!detailPulseRuns())
		{
			host.ReleaseFallback("detail pulse");
			host.ReleaseFallback("detail pulse scene judge");
			host.ReleaseFallback("product.detail_pulse");
			host.ReleaseFallback("product.detail_pulse.crop");
		}
		if (!textureRestoreRuns())
		{
			host.ReleaseFallback("texture restore");
			host.ReleaseFallback("texture restore scene judge");
			host.ReleaseFallback("product.texture_restore");
		}
		if (!detailPulseRuns() && !textureRestoreRuns())
			return;
		DetailPulse::Module& detailPulse = *b.detailPulse;
		TextureRestore::Module& textureRestore = *b.textureRestore;
		const DetailPulse::Params& detailPulseParams = *b.detailPulseParams;
		const TextureRestore::Params& textureRestoreParams = *b.textureRestoreParams;
		const pl_dispatch dispatch = host.Dispatch();
		const pl_gpu gpu = host.Gpu();
		auto syncPulseFail = [&]() {
			if (detailPulse.LastError() != detailPulseFailLogged)
				DebugLog::Log("Detail pulse stabilise: not applied (%s; %llu frames so far); the frame is rendered without it",
					detailPulse.LastError().c_str(), detailPulse.Failures());
			detailPulseFailLogged = detailPulse.LastError();
			*b.detailPulseInactive = detailPulse.LastError();
			const FallbackCatalog::Decision d = FallbackCatalog::DetailPulseFailed(true, detailPulse.LastError());
			host.EngageFallback(d.id, d.reason);
			host.ReleaseFallback("detail pulse scene judge");
		};
		auto syncRestoreFail = [&]() {
			if (textureRestore.LastError() != textureRestoreFailLogged)
				DebugLog::Log("Texture restore: not applied (%s; %llu frames so far); the frame is rendered without it",
					textureRestore.LastError().c_str(), textureRestore.Failures());
			textureRestoreFailLogged = textureRestore.LastError();
			*b.textureRestoreInactive = textureRestore.LastError();
			const FallbackCatalog::Decision d = FallbackCatalog::TextureRestoreFailed(true, textureRestore.LastError());
			host.EngageFallback(d.id, d.reason);
			host.ReleaseFallback("texture restore scene judge");
		};
		if (run.path == Path::CrossfadeFrom)
		{
			// The decision of this source frame on the picture's own bands (ApplyForeign: another
			// geometry, never advancing), so neither drops out in one step when a fade starts.
			const double ratio = rebaseFactor() > 0.0 ? run.factorY / rebaseFactor() : 1.0;
			if (detailPulseRuns() && run.sequence != 0 && detailPulse.HistorySequence() == run.sequence)
			{
				DetailPulse::Params p = detailPulseParams;
				p.planeLines = detailPulseParams.planeLines * ratio;
				pl_frame pulsed{};
				if (detailPulse.ApplyForeign(gpu, dispatch, frame, p, pulsed))
					frame = pulsed;
				else
					syncPulseFail();   // W23-IR-L2: never swallow CrossfadeFrom failure
			}
			if (textureRestoreRuns() && run.sequence != 0 && textureRestore.HistorySequence() == run.sequence)
			{
				TextureRestore::Params p = textureRestoreParams;
				p.planeLines = textureRestoreParams.planeLines * ratio;
				pl_frame restored{};
				if (textureRestore.ApplyForeign(gpu, dispatch, frame, p, restored))
					frame = restored;
				else
					syncRestoreFail();   // W23-IR-L2: never swallow CrossfadeFrom failure
			}
			return;
		}
		const bool rebased = (run.factorX < 1.0 || run.factorY < 1.0);
		if (run.path == Path::Extra)
		{
			// An extra shows its source frame's decision (a repeat of the sequence the history
			// advanced on with A), so the detail level does not change from refresh to refresh.
			// Never advances: skipped when A's own frame was not processed (another sequence).
			bool pulseRanExtra = false;
			if (detailPulseRuns() && detailPulseParams.sequence == run.sequence &&
				detailPulse.HistorySequence() == run.sequence && run.sequence != 0)
			{
				pl_frame pulsed{};
				if (detailPulse.Apply(gpu, dispatch, frame, detailPulseParams, pulsed, run.debandRan || rebased))
				{
					frame = pulsed;
					pulseRanExtra = true;
				}
				else
					syncPulseFail();   // W23-IR-L2: never swallow Extra failure
			}
			if (textureRestoreRuns() && textureRestoreParams.sequence == run.sequence &&
				textureRestore.HistorySequence() == run.sequence && run.sequence != 0)
			{
				pl_frame restored{};
				TextureRestore::Params restoreParams = textureRestoreParams;
				restoreParams.upstreamProcessed = run.debandRan;
				restoreParams.pulseRan = pulseRanExtra;
				if (textureRestore.Apply(gpu, dispatch, frame, restoreParams, restored, rebased))
					frame = restored;
				else
					syncRestoreFail();   // W23-IR-L2: never swallow Extra failure
			}
			return;
		}
		// Main. A Stage B picture between frames takes its frame's decision as a repeat (no
		// refresh-to-refresh detail flicker). The history advances once per source frame on A
		// itself (processed by the stages before this one, as drawn): A's first draw.
		bool pulseAFailed = false, restoreAFailed = false;
		if (run.phasePicture && !run.cadenceRepeat && run.aNeeded && run.aReady &&
			((detailPulseRuns() && detailPulse.HistorySequence() != run.sequence) ||
			 (textureRestoreRuns() && textureRestore.HistorySequence() != run.sequence)))
		{
			pl_frame aFrame = run.aFrame;
			bool pulseRanA = false;
			if (detailPulseRuns())
			{
				pl_frame pulsedA{};
				if (detailPulse.Apply(gpu, dispatch, aFrame, detailPulseParams, pulsedA, run.debandRanA || rebased))
				{
					aFrame = pulsedA;
					pulseRanA = true;
				}
				else
				{
					syncPulseFail();
					run.aReady = false;
					pulseAFailed = true;
				}
			}
			if (textureRestoreRuns())
			{
				pl_frame restoredA{};
				TextureRestore::Params restoreParamsA = textureRestoreParams;
				restoreParamsA.upstreamProcessed = run.debandRanA;
				restoreParamsA.pulseRan = pulseRanA;
				if (!textureRestore.Apply(gpu, dispatch, aFrame, restoreParamsA, restoredA, rebased))
				{
					syncRestoreFail();
					run.aReady = false;
					restoreAFailed = true;
				}
			}
		}
		bool pulseRanMain = false;
		if (detailPulseRuns() && !pulseAFailed)
		{
			DetailLookAhead(run);
			pl_frame pulsed{};
			if (detailPulse.Apply(gpu, dispatch, frame, detailPulseParams, pulsed, run.debandRan || rebased))
			{
				frame = pulsed;
				pulseRanMain = true;
				b.detailPulseInactive->clear();
				host.ReleaseFallback("detail pulse");
				{
					const FallbackCatalog::Decision sj = FallbackCatalog::SceneJudgeUnavailable("detail pulse", detailPulse.SceneJudgeUnavailable(), detailPulse.SceneJudgeWhy());
					if (sj.engaged) host.EngageFallback(sj.id, sj.reason); else host.ReleaseFallback(sj.id.c_str());
				}
				const std::string& pWhy = !detailPulse.LastBandMemoFallback().empty() ? detailPulse.LastBandMemoFallback() : detailPulse.LastP11EnergyFallback();
				if (!pWhy.empty())
				{
					const FallbackCatalog::Decision pd = FallbackCatalog::ProductFallback("product.detail_pulse", pWhy);
					host.EngageFallback(pd.id, pd.reason);
				}
				else
					host.ReleaseFallback("product.detail_pulse");
				if (detailPulse.LastP11CropBandsMissing() && !detailPulse.LastP11CropNote().empty())
				{
					const FallbackCatalog::Decision cd = FallbackCatalog::ProductFallback("product.detail_pulse.crop",
						detailPulse.LastP11CropNote());
					host.EngageFallback(cd.id, cd.reason);
				}
				else
					host.ReleaseFallback("product.detail_pulse.crop");
			}
			else
			{
				syncPulseFail();
				host.ReleaseFallback("product.detail_pulse");
				host.ReleaseFallback("product.detail_pulse.crop");
			}
		}
		else if (!detailPulseRuns())
		{
			host.ReleaseFallback("detail pulse");
			host.ReleaseFallback("detail pulse scene judge");
			host.ReleaseFallback("product.detail_pulse");
			host.ReleaseFallback("product.detail_pulse.crop");
		}
		if (textureRestoreRuns() && !restoreAFailed)
		{
			pl_frame restored{};
			TextureRestore::Params restoreParams = textureRestoreParams;
			restoreParams.upstreamProcessed = run.debandRan;
			restoreParams.pulseRan = pulseRanMain;
			if (textureRestore.Apply(gpu, dispatch, frame, restoreParams, restored, rebased))
			{
				frame = restored;
				b.textureRestoreInactive->clear();
				host.ReleaseFallback("texture restore");
				{
					const FallbackCatalog::Decision sj = FallbackCatalog::SceneJudgeUnavailable("texture restore", textureRestore.SceneJudgeUnavailable(), textureRestore.SceneJudgeWhy());
					if (sj.engaged) host.EngageFallback(sj.id, sj.reason); else host.ReleaseFallback(sj.id.c_str());
				}
				const std::string& pWhy = textureRestore.LastP11EnergyFallback();
				if (!pWhy.empty())
				{
					const FallbackCatalog::Decision pd = FallbackCatalog::ProductFallback("product.texture_restore", pWhy);
					host.EngageFallback(pd.id, pd.reason);
				}
				else
					host.ReleaseFallback("product.texture_restore");
			}
			else
			{
				syncRestoreFail();
				host.ReleaseFallback("product.texture_restore");
			}
		}
		else if (!textureRestoreRuns())
		{
			host.ReleaseFallback("texture restore");
			host.ReleaseFallback("texture restore scene judge");
			host.ReleaseFallback("product.texture_restore");
		}
	}

	// scaling.route_4k (Q2-B2 / S3-B2: pre-render 4K/processing-resolution upscaler via ScalerPass + HybridBlend).
	// Off / Original / slot off: zero GPU passes, zero allocations, byte-identical passthrough.
	void Segment::Route4k(StageRun& run, pl_frame& frame)
	{
		if (!route4k || route4k->cfg.mode == Route4k::Mode::Off || route4k->temporal)
		{
			if (run.path == Path::Main && route4k && route4k->fallbackEngaged)
			{
				host.ReleaseFallback("4K route");
				route4k->fallbackEngaged = false;
			}
			return;
		}
		if (route4k->mainFailed && route4k->failKey == route4k->planKey)
			return;
		const pl_tex lumaIn = frame.num_planes > 0 ? frame.planes[0].texture : nullptr;
		if (!lumaIn || lumaIn->params.w <= 0 || lumaIn->params.h <= 0)
			return;
		const int inW = lumaIn->params.w;
		const int inH = lumaIn->params.h;
		const int delivW = route4k->deliveredW > 0 ? route4k->deliveredW : inW;
		const int delivH = route4k->deliveredH > 0 ? route4k->deliveredH : inH;
		const int outW = route4k->outputW > 0 ? route4k->outputW : delivW;
		const int outH = route4k->outputH > 0 ? route4k->outputH : delivH;
		const bool wasRebased = (run.factorX < 1.0 || run.factorY < 1.0);
		const Route4k::PlanResult plan = Route4k::Plan(inW, inH, delivW, delivH, outW, outH,
			wasRebased, slots().Runs(Id::ScalingRoute4k), slots().OriginalPathway(), route4k->cfg);
		if (!plan.shouldRun)
		{
			if (run.path == Path::Main)
			{
				if (!CrossfadeRebaseActive())
					ReleaseRoute4kGpu();
				if (route4k->fallbackEngaged)
				{
					host.ReleaseFallback("4K route");
					route4k->fallbackEngaged = false;
				}
			}
			return;
		}
		const int slot = (run.path == Path::Main) ? 0 : (run.path == Path::Extra ? 1 : 2);
		Route4k::Terms terms = route4k->termDefaults;
		terms.liveTermsRequested = true;
		const Vpv::Hub::CurrentFrame cf = Vpv::Hub::ThisThreadFrame();
		const uint64_t termSeq = run.pictureSequence != 0 ? run.pictureSequence
			: (run.sequence != 0 ? run.sequence : static_cast<uint64_t>(cf.seq > 0 ? cf.seq : 0));
		terms.sequence = termSeq;
		terms.deliveredW = delivW;
		terms.deliveredH = delivH;
		// HIGH-1 + NEW-02: never acquire kP3AnalysisField on Path::Extra (FieldAhead failed; matches Deband & RebaseOwnerFills H-02).
		// When motion is enabled on a 2-axis frame, Path::Extra degrades conservatively to motionFloor and reports why visibly.
		const bool motionEnabled = !plan.oneAxis && AdaptiveDownscale::MotionSanitizeUnit(terms.motionStrength) > 0.0f;
		const bool wantMotion = (run.path != Path::Extra) && motionEnabled;
		VpSkeleton::AcquireResult rEdge, rP10g, rRgbSplit, rField;
		if (cf.Valid() && termSeq != 0)
		{
			const Vpv::Skeleton::FrameMemo fm = Vpv::Skeleton::MemoForHost(cf.host, termSeq);
			if (fm.Valid())
			{
				if (frame.repr.sys != PL_COLOR_SYSTEM_RGB)
					rEdge = fm.memo->Acquire(VpSkeleton::kEdgeMap, termSeq, VpSkeleton::AcquireForm::Gpu);
				if (rEdge.Ok() && rEdge.gpu.Valid() && rEdge.gpu.resource != nullptr)
				{
					terms.edgeTex = static_cast<pl_tex>(rEdge.gpu.resource);
				}
				else if (frame.repr.sys == PL_COLOR_SYSTEM_RGB)
				{
					// Wave-2 B-13 / F-14: native RGB (r210 / r12b / ARGB / BGRA) has no P13 plane-0 Y view;
					// always offer the 3/4-component stage RGB texture (lumaIn) with frame.repr.sys and
					// frame.color.primaries so 3-component DispatchEdgeMapStage computes full-weight luma.
					pl_tex stageTex = lumaIn;
					const uint8_t edgeStage = VpSkeleton::VariantKey::StageAfter(static_cast<uint8_t>(Id::ScalingRoute4k));
					const uint16_t ordinal = route4k->edgeOrdinal.Next(termSeq);
					Vpv::Capture::StagePicture pic{};
					pic.seq = termSeq;
					pic.stage = edgeStage;
					pic.ordinal = ordinal;
					pic.tex = stageTex;
					pic.color = frame.color;
					pic.system = frame.repr.sys;
					pic.primaries = frame.color.primaries;
					pic.origin = "scaling.route_4k (RGB)";
					if (stageTex && Vpv::Capture::SourcePlanes::OfferStage(cf.host, pic))
					{
						rEdge = fm.memo->Acquire(VpSkeleton::kEdgeMap, termSeq, VpSkeleton::AcquireForm::Gpu,
							Vpv::Regions::EdgeMapStageKey(edgeStage, static_cast<uint32_t>(stageTex->params.w),
								static_cast<uint32_t>(stageTex->params.h), ordinal));
					}
					if (rEdge.Ok() && rEdge.gpu.Valid() && rEdge.gpu.resource != nullptr)
					{
						terms.edgeTex = static_cast<pl_tex>(rEdge.gpu.resource);
						terms.edgeIsStageEightBit = true;
					}
					else
					{
						terms.edgeMissingWhy = rEdge.Ok() ? "invalid GPU handle" : VpSkeleton::Token(rEdge.cause);
					}
				}
				else
				{
					terms.edgeMissingWhy = rEdge.Ok() ? "invalid GPU handle" : VpSkeleton::Token(rEdge.cause);
				}

				if (frame.repr.sys != PL_COLOR_SYSTEM_RGB)
					rP10g = fm.memo->Acquire(VpSkeleton::kP10gGrainLevel, termSeq, VpSkeleton::AcquireForm::Gpu);
				if (rP10g.Ok() && rP10g.gpu.Valid() && rP10g.gpu.resource != nullptr)
				{
					terms.p10gTex = static_cast<pl_tex>(rP10g.gpu.resource);
					if (const auto* gf = GrainSplit::LevelGpu::FactsOf(rP10g))
					{
						if (gf->codeToEightBit > 0.0 && std::isfinite(gf->codeToEightBit))
							terms.p10gCodeToEightBit = static_cast<float>(gf->codeToEightBit);
						if (gf->blockPx > 0)
							terms.p10gBlockPx = gf->blockPx;
						terms.p10gOriginPx[0] = gf->originPx[0];
						terms.p10gOriginPx[1] = gf->originPx[1];
					}
				}
				else if (frame.repr.sys == PL_COLOR_SYSTEM_RGB)
				{
					// Wave-2 B-13: on single-plane RGB (r210 / r12b), acquire kP10GrainSplit on plane=2 (Green component)
					// at the active stage and bind Frame::blocks (.x = N_b) directly with zero private allocations.
					const int rgbBits = (frame.repr.bits.color_depth >= 8 && frame.repr.bits.color_depth <= 16)
						? frame.repr.bits.color_depth : 10;
					const double rgbScale = (std::max)(1.0, static_cast<double>(RegionEvidence::BlockSizeFor(inH)) / 16.0);
					const uint8_t rgbStage = wasRebased ? VpRebase::OwnerFills::RebasedStage() : 0u;
					VpSkeleton::VariantKey gvk = GrainSplit::Gpu::VariantFor(inW, inH, rgbScale, rgbBits, GrainSplit::Gpu::ActiveRect{}, rgbStage);
					gvk.plane = 2u;   // G channel (1..3 = R, G, B in GrainSplitVariantOwner)
					rRgbSplit = fm.memo->Acquire(VpSkeleton::kP10GrainSplit, termSeq, VpSkeleton::AcquireForm::Gpu, gvk);
					const GrainSplit::Gpu::Frame* gFrame = GrainSplit::Gpu::FrameOf(rRgbSplit);
					if (gFrame != nullptr && gFrame->blocks != nullptr)
					{
						terms.p10gTex = gFrame->blocks;
						terms.p10gBlockPx = gFrame->B > 0 ? gFrame->B : 16;
						terms.p10gCodeToEightBit = static_cast<float>(255.0 / static_cast<double>((1 << rgbBits) - 1));
						const GrainSplit::Gpu::ActiveRect org = GrainSplit::Gpu::BlockOrigin(*gFrame);
						terms.p10gOriginPx[0] = org.x0;
						terms.p10gOriginPx[1] = org.y0;
						if (!wasRebased)
						{
							terms.deliveredW = inW;
							terms.deliveredH = inH;
						}
					}
					else
					{
						terms.p10gMissingWhy = rRgbSplit.Ok() ? "invalid GPU handle" : VpSkeleton::Token(rRgbSplit.cause);
					}
				}
				else
				{
					terms.p10gMissingWhy = rP10g.Ok() ? "invalid GPU handle" : VpSkeleton::Token(rP10g.cause);
				}

				// Wave-2 B-07 / B-06: P14g kSourceGeometry & P14 kSourceIdentity live in HeldState on SourceResolutionMonitor.
				// Query the monitor directly when bound; fall back to SkeletonMemo only when an explicit test fill is registered.
				Host::ScalingForensics sf{};
				const bool haveMonitorForensics = host.ReadScalingForensics(termSeq, delivW, delivH, inW, inH, sf);
				if (haveMonitorForensics)
				{
					if (!wasRebased && sf.haveCodedRatio)
					{
						terms.codedRatioX = sf.codedRatioX;
						terms.codedRatioY = sf.codedRatioY;
						terms.upstreamSharpenConf = sf.upstreamSharpenConf;
					}
					if (sf.haveQuantStep)
						terms.quantStepCodes10 = sf.quantStepCodes10;
				}
				else
				{
					if (!wasRebased && fm.memo->HasOwnerFill(VpSkeleton::kSourceGeometry, VpSkeleton::AcquireForm::Cpu))
					{
						const VpSkeleton::AcquireResult rGeom = fm.memo->Acquire(VpSkeleton::kSourceGeometry, termSeq, VpSkeleton::AcquireForm::Cpu);
						SourceGeometry::Record gRec{};
						if (rGeom.Ok() && rGeom.cpu != nullptr && rGeom.cpuBytes >= SourceGeometry::kHeaderBytes + SourceGeometry::kPayloadBytes)
						{
							SourceGeometry::Packed gPacked{};
							std::memcpy(gPacked.bytes, rGeom.cpu, (std::min)(rGeom.cpuBytes, sizeof(gPacked.bytes)));
							if (SourceGeometry::Unpack(gPacked, gRec) &&
								(gRec.flags & SourceIdentity::Geometry::kFlagShadow) == 0u)
							{
								const SourceGeometry::ConfidentGeometry cg = SourceGeometry::ConfidentOf(gRec, SourceGeometry::Delivered{ delivW, delivH });
								if (cg.AnyConfident())
								{
									terms.codedRatioX = cg.axis[0].confident ? static_cast<float>(cg.axis[0].ratio) : 1.0f;
									terms.codedRatioY = cg.axis[1].confident ? static_cast<float>(cg.axis[1].ratio) : 1.0f;
								}
								float sharpConf = 0.0f;
								for (int a = 0; a < 2; ++a)
								{
									if (cg.axis[a].confident && cg.axis[a].sharpen.present && cg.axis[a].sharpen.amount > 0.0f)
										sharpConf = (std::max)(sharpConf, HybridBlend::SanitizeUnit(cg.axis[a].sharpen.conf));
								}
								terms.upstreamSharpenConf = sharpConf;
							}
						}
					}
					if (fm.memo->HasOwnerFill(VpSkeleton::kSourceIdentity, VpSkeleton::AcquireForm::Cpu))
					{
						const VpSkeleton::AcquireResult rId = fm.memo->Acquire(VpSkeleton::kSourceIdentity, termSeq, VpSkeleton::AcquireForm::Cpu);
						SourceIdentity::Record idRec{};
						if (rId.Ok() && rId.cpu != nullptr && rId.cpuBytes >= sizeof(SourceIdentity::Packed))
						{
							SourceIdentity::Packed idPacked{};
							std::memcpy(idPacked.bytes, rId.cpu, sizeof(idPacked.bytes));
							if (SourceIdentity::Unpack(idPacked, idRec) &&
								(idRec.flags & SourceIdentity::kFlagConsensusOn) != 0u &&
								(idRec.flags & SourceIdentity::kFlagShadow) == 0u &&
								idRec.maxAgeUs > 0 && idRec.bitDepthOrigin != 0u &&
								idRec.quantStepCodes > 0.0f && std::isfinite(idRec.quantStepCodes))
							{
								terms.quantStepCodes10 = idRec.quantStepCodes;
							}
						}
					}
				}

				if (wantMotion)
				{
					rField = fm.memo->Acquire(VpSkeleton::kP3AnalysisField, termSeq, VpSkeleton::AcquireForm::Gpu);
					if (rField.Ok() && rField.gpu.Valid() && rField.gpu.resource != nullptr)
					{
						terms.field = static_cast<pl_tex>(rField.gpu.resource);
						if (const VpMotion::VerifiedField* vf = VpMotion::P3FieldFactsOf(rField))
						{
							terms.frameTrust = vf->trust;
							if (vf->blockSize > 0)
								terms.fieldBlockPx = vf->blockSize;
							if (vf->scaleToSourcePx > 0.0f && std::isfinite(vf->scaleToSourcePx))
								terms.fieldScaleToSourcePx = vf->scaleToSourcePx;
						}
						if (terms.frameTrust == nullptr)
							terms.motionMissingWhy = "P3 frameTrust missing";
					}
					else
					{
						terms.motionMissingWhy = rField.Ok() ? "invalid GPU handle" : VpSkeleton::Token(rField.cause);
					}

					// Wave-2 B-08: P17 kFocusMap per-block optical defocus gate folded into UpdateMotion (MOTION_BODY).
					const VpSkeleton::AcquireResult rFocus =
						(fm.memo->HasOwnerFill(VpSkeleton::kFocusMap, VpSkeleton::AcquireForm::Cpu) || fm.memo->HasLaneSource())
							? fm.memo->Acquire(VpSkeleton::kFocusMap, termSeq, VpSkeleton::AcquireForm::Cpu)
							: fm.memo->TryReadPublishedCpu(VpSkeleton::kFocusMap, termSeq);
					if (rFocus.Ok() && rFocus.cpu != nullptr &&
						rFocus.cpuBytes >= static_cast<size_t>(FocusMap::kBytesPerBlock) &&
						(rFocus.cpuBytes % static_cast<size_t>(FocusMap::kBytesPerBlock)) == 0u)
					{
						const size_t nBlocks = rFocus.cpuBytes / static_cast<size_t>(FocusMap::kBytesPerBlock);
						int fw = 0, fh = 0;
						if (rFocus.gpu.width > 0u && rFocus.gpu.height > 0u)
						{
							if (static_cast<size_t>(rFocus.gpu.width) * static_cast<size_t>(rFocus.gpu.height) == nBlocks)
							{
								fw = static_cast<int>(rFocus.gpu.width);
								fh = static_cast<int>(rFocus.gpu.height);
							}
							else
							{
								const FocusMap::Geometry fg = FocusMap::Geometry::Make(static_cast<int>(rFocus.gpu.width), static_cast<int>(rFocus.gpu.height));
								if (static_cast<size_t>(fg.gw) * static_cast<size_t>(fg.gh) == nBlocks)
								{
									fw = fg.gw;
									fh = fg.gh;
								}
							}
						}
						if ((fw <= 0 || fh <= 0) && delivW > 0 && delivH > 0)
						{
							const FocusMap::Geometry fg = FocusMap::Geometry::Make(delivW, delivH);
							if (static_cast<size_t>(fg.gw) * static_cast<size_t>(fg.gh) == nBlocks)
							{
								fw = fg.gw;
								fh = fg.gh;
							}
						}
						if ((fw <= 0 || fh <= 0) && terms.field != nullptr &&
							static_cast<size_t>(terms.field->params.w) * static_cast<size_t>(terms.field->params.h) == nBlocks)
						{
							fw = terms.field->params.w;
							fh = terms.field->params.h;
						}
						if (fw > 0 && fh > 0 && static_cast<size_t>(fw) * static_cast<size_t>(fh) == nBlocks)
						{
							terms.focusW = fw;
							terms.focusH = fh;
							terms.focusRG16.resize(nBlocks * 2u);
							const uint8_t* raw = rFocus.cpu;
							for (size_t i = 0; i < nBlocks; ++i)
							{
								const FocusMap::Block blk = FocusMap::Unpack(raw + i * static_cast<size_t>(FocusMap::kBytesPerBlock));
								const bool validBlk = (blk.flags & FocusMap::kValid) != 0u;
								const float d = validBlk ? HybridBlend::SanitizeUnit(blk.defocus) : 0.0f;
								const float c = validBlk ? HybridBlend::SanitizeUnit(blk.confidence) : 0.0f;
								terms.focusRG16[i * 2u + 0u] = static_cast<uint16_t>(std::lround(d * 65535.0f));
								terms.focusRG16[i * 2u + 1u] = static_cast<uint16_t>(std::lround(c * 65535.0f));
							}
						}
					}

					::FrameAnalysis::Scene scene{};
					if (Vpv::Skeleton::SceneGroupOf(cf.host, termSeq, scene))
						terms.cut = scene.cut;
				}
				else if (motionEnabled && run.path == Path::Extra)
				{
					terms.motionMissingWhy = "Path::Extra gated (FieldAhead unavailable)";
				}
			}
			else
			{
				terms.edgeMissingWhy = "no skeleton memo";
				terms.p10gMissingWhy = "no skeleton memo";
				if (motionEnabled)
					terms.motionMissingWhy = (run.path == Path::Extra)
						? "Path::Extra gated (FieldAhead unavailable)"
						: "no skeleton memo";
			}
		}
		else
		{
			const char* why = !cf.Valid() ? "no frame context" : "sequence 0";
			terms.edgeMissingWhy = why;
			terms.p10gMissingWhy = why;
			if (motionEnabled)
				terms.motionMissingWhy = (run.path == Path::Extra)
					? "Path::Extra gated (FieldAhead unavailable)"
					: why;
		}
		pl_frame routed{};
		route4k->gpuAllocated = true;
		const bool applied = route4k->mod.Apply(host.Gpu(), host.Dispatch(), frame, plan, route4k->cfg, routed, slot, terms);
		const FallbackCatalog::Decision fb = route4k->mod.Fallback();
		if (applied)
		{
			frame = routed;
		}
		else if (run.path == Path::Main)
		{
			route4k->mainFailed = true;
			route4k->failKey = route4k->planKey;
			route4k->planned.shouldRun = false;
			route4k->postFactorX = run.factorX;
			route4k->postFactorY = run.factorY;
			if (!CrossfadeRebaseActive())
				ReleaseRoute4kGpu();
		}
		else if (run.path == Path::CrossfadeFrom)
		{
			run.ready = false;
		}
		if (fb.engaged)
		{
			host.EngageFallback(fb.id, fb.reason);
			route4k->fallbackEngaged = true;
		}
		else if (run.path == Path::Main && route4k->fallbackEngaged)
		{
			host.ReleaseFallback(fb.id);
			route4k->fallbackEngaged = false;
		}
		if (run.path == Path::Main && !route4k->mod.Status().empty() && route4k->mod.Status() != route4k->statusLogged)
		{
			route4k->statusLogged = route4k->mod.Status();
			DebugLog::Log("%s", route4k->statusLogged.c_str());
		}
	}

	// detail_pulse_stabilise's look-ahead (optional): the next source frame's band energies when
	// it is already uploaded (the de-judder's B) and no re-base is engaged; once per new source
	// frame. Hunt 3 F4: in Apply's domain - B through VP's debander (per picture, its look-ahead
	// slot) when the debander runs on this frame. Also checked on a reused entrance result.
	void Segment::DetailLookAhead(const StageRun& run)
	{
		if (!detailPulseRuns() || !slots().Runs(Id::RepairTextureRestore))
			return;
		uint64_t& detailPulseAheadSequence = *b.detailPulseAheadSequence;
		const Host::NextUpload next = host.Next();
		if (!run.cadenceRepeat && run.nextSequence != 0 && detailPulseAheadSequence != run.nextSequence &&
			next.sequence == run.nextSequence && next.luma && next.chroma &&
			!next.rgbLuma && run.image && run.image->num_planes == 2 && rebaseFactor() == 1.0 && rebaseFactorX() == 1.0)
		{
			const pl_dispatch dispatch = host.Dispatch();
			detailPulseAheadSequence = run.nextSequence;
			pl_frame nextFrame = *run.image;
			nextFrame.planes[0].texture = next.luma;
			nextFrame.planes[1].texture = next.chroma;
			if (run.source && run.source->num_planes == nextFrame.num_planes && nextFrame.planes[0].texture)
			{
				const int lumaW = nextFrame.planes[0].texture->params.w;
				const int lumaH = nextFrame.planes[0].texture->params.h;
				for (int p = 1; p < nextFrame.num_planes; ++p)
				{
					const pl_tex tex = nextFrame.planes[p].texture;
					if (tex)
					{
						nextFrame.planes[p].shift_x = (tex->params.w < lumaW) ? run.source->planes[p].shift_x : 0.0f;
						nextFrame.planes[p].shift_y = (tex->params.h < lumaH) ? run.source->planes[p].shift_y : 0.0f;
					}
				}
			}
			VpDebander::Module* lookAheadDebander = debandThreshold() > 0.0 && slots().Runs(Id::RepairDeband) ? b.debander : nullptr;
			const Vpv::Hub::CurrentFrame cf = Vpv::Hub::ThisThreadFrame();
			VpSkeleton::SkeletonMemo* nextMemo = cf.Valid() ? Vpv::Skeleton::MemoForHost(cf.host, next.sequence).memo.get() : nullptr;
			DetailPulse::Params aheadPulse = *b.detailPulseParams;
			aheadPulse.memo = nextMemo;
			VpDebander::Params aheadDeband = b.vpDebandParams ? *b.vpDebandParams : VpDebander::Params();
			aheadDeband.memo = nextMemo;
			if (cf.Valid() && next.sequence != 0)
			{
				const auto existingNext = Vpv::Capture::SourcePlanes::Find(cf.host, next.sequence);
				if (!existingNext || existingNext->generation < 0)
					OfferBPlanes(cf.host, next.sequence, 0, nextFrame);
			}
			if (!b.detailPulse->MeasureAhead(host.Gpu(), dispatch, nextFrame, next.sequence, aheadPulse,
				lookAheadDebander, b.vpDebandParams ? &aheadDeband : nullptr) &&
				lookAheadDebander && lookAheadDebander->Failures() > 0 && lookAheadDebander->LastFailureError() != debandFailLogged)
			{
				DebugLog::Log("VP deband failed (%s; %llu failures so far); the frame is rendered without it",
					lookAheadDebander->LastFailureError().c_str(), lookAheadDebander->Failures());
				debandFailLogged = lookAheadDebander->LastFailureError();
			}
		}
	}

	pl_rect2df NormalisedActivePicture(int nativeWidth, int nativeHeight, bool hasPicture,
		int rasterW, int rasterH, int left, int top, int right, int bottom, const pl_rect2df& crop)
	{
		pl_rect2df activePic{};
		if (nativeWidth <= 0 || nativeHeight <= 0)
			return activePic;
		if (hasPicture && rasterW == nativeWidth && rasterH == nativeHeight && right > left && bottom > top)
		{
			activePic.x0 = static_cast<float>(left) / static_cast<float>(nativeWidth);
			activePic.y0 = static_cast<float>(top) / static_cast<float>(nativeHeight);
			activePic.x1 = static_cast<float>(right) / static_cast<float>(nativeWidth);
			activePic.y1 = static_cast<float>(bottom) / static_cast<float>(nativeHeight);
		}
		else if (std::isfinite(crop.x0) && std::isfinite(crop.y0) &&
			std::isfinite(crop.x1) && std::isfinite(crop.y1))
		{
			const float x0 = (std::min)(crop.x0, crop.x1);
			const float x1 = (std::max)(crop.x0, crop.x1);
			const float y0 = (std::min)(crop.y0, crop.y1);
			const float y1 = (std::max)(crop.y0, crop.y1);
			if (x1 > x0 && y1 > y0)
			{
				activePic.x0 = x0 / static_cast<float>(nativeWidth);
				activePic.y0 = y0 / static_cast<float>(nativeHeight);
				activePic.x1 = x1 / static_cast<float>(nativeWidth);
				activePic.y1 = y1 / static_cast<float>(nativeHeight);
			}
		}
		return activePic;
	}

	// Slot 70 (CR-B Stage 1 / 2026-12-26 RELEASE): log-only player-upsample undo detector + empty bit-exact CR-2 slot.
	// Delivered planes are NOT modified here while undo remains log-only awaiting approval.
	void Segment::RepairEncodingChroma(StageRun& /*run*/, pl_frame& frame)
	{
		if (!chroma || slots().OriginalPathway() || !b.chromaRepair || *b.chromaRepair != "baseline")
			return;
		// Dispatch lightweight metadata/policy pass through ChromaRepairModule in strict log-only mode
		// (no GPU readback / no pixel mutation on the render thread; CR-2 remains NullPassThroughLaw).
		Vpv::Chroma::PlaneBufferF32 metaPlane;
		metaPlane.width = 1;
		metaPlane.height = 1;
		metaPlane.stride = 1;
		metaPlane.data.assign(1, 0.0f);

		Vpv::Chroma::UndoParams up;
		up.enabled = true;
		up.logOnly = true;
		up.chain.logOnly = true;
		up.lumaWidth = (frame.num_planes > 0 && frame.planes[0].texture) ? frame.planes[0].texture->params.w : 0;
		up.lumaHeight = (frame.num_planes > 0 && frame.planes[0].texture) ? frame.planes[0].texture->params.h : 0;
		up.chain.deliveredBitDepth = static_cast<uint8_t>(
			frame.repr.bits.color_depth > 0 ? frame.repr.bits.color_depth : 10);
		up.chain.isDolbyVisionTunnel = (frame.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION);
		up.chain.isBt2020Pq =
			(frame.repr.sys == PL_COLOR_SYSTEM_BT_2100_PQ ||
			 (frame.color.primaries == PL_COLOR_PRIM_BT_2020 && frame.color.transfer == PL_COLOR_TRC_PQ));
		if (frame.repr.sys == PL_COLOR_SYSTEM_RGB || frame.repr.sys == PL_COLOR_SYSTEM_XYZ)
			up.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Rgb;
		else if (frame.num_planes >= 2 && frame.planes[0].texture && frame.planes[1].texture)
		{
			const int lw = frame.planes[0].texture->params.w;
			const int lh = frame.planes[0].texture->params.h;
			const int cw = frame.planes[1].texture->params.w;
			const int ch = frame.planes[1].texture->params.h;
			if (cw == lw && ch == lh)
				up.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv444;
			else if (cw < lw && ch == lh)
				up.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv422;
			else
				up.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv420;
		}
                if (b.hasExplicitChromaSiting && *b.hasExplicitChromaSiting && frame.num_planes >= 2 && frame.planes[1].texture)
                {
                        const float sx = frame.planes[1].shift_x;
                        const float sy = frame.planes[1].shift_y;
                        if (std::fabs(sx) < 1e-4f && std::fabs(sy) < 1e-4f)
                                up.chain.statedSiting = SourceGeometry::ChromaSitingKind::Center;
                        else if (sx < -0.25f && sy < -0.25f)
                                up.chain.statedSiting = SourceGeometry::ChromaSitingKind::TopLeft;
                        else if (sx < -0.25f && std::fabs(sy) < 1e-4f)
                                up.chain.statedSiting = SourceGeometry::ChromaSitingKind::Left;
                }
		// Keep native grid until dwell worker confirms player-enlarged with unique filter+siting match.
		up.chain.gridState = SourceGeometry::ChromaGridState::Native;

		const std::string upMode = b.chromaUpscaleVp ? *b.chromaUpscaleVp : std::string("off");
		const Vpv::Chroma::ChromaRepairSettings rs =
			Vpv::Chroma::ParseChromaRepairSettings(*b.chromaRepair, upMode, false);
		++chroma->repairCalls;
                const Vpv::Chroma::ChromaRepairOutput repairOut =
                        chroma->repairMod.ProcessFrame(metaPlane, metaPlane, metaPlane, nullptr, 0.0f, up, rs);
                if (!repairOut.undoLogLine.empty())
                {
                        if (repairOut.undoLogLine != chroma->lastUndoLogLine)
                        {
                                chroma->lastUndoLogLine = repairOut.undoLogLine;
                                DebugLog::Log("%s", repairOut.undoLogLine.c_str());
                        }
                }
                if (repairOut.status.lumaSitingMismatchWarn)
                {
                        if (chroma->lastWarnCall == 0 || chroma->repairCalls - chroma->lastWarnCall >= 120)
                        {
                                chroma->lastWarnCall = chroma->repairCalls;
                                DebugLog::Log("ChromaRepair: luma-inferred siting disagrees with stated/default siting (warn only)");
                        }
                }
                if (repairOut.status.fallbackEngaged && !repairOut.status.fallbackReason.empty())
                {
                        if (!chroma->repairFallbackEngaged || repairOut.status.fallbackReason != chroma->lastRepairFallback)
                        {
                                chroma->repairFallbackEngaged = true;
                                chroma->repairFallbackLogged = repairOut.status.fallbackReason;
                                chroma->lastRepairFallback = repairOut.status.fallbackReason;
                                host.EngageFallback("chroma repair", repairOut.status.fallbackReason);
                        }
                }
                else if (!repairOut.status.fallbackEngaged && chroma->repairFallbackEngaged)
                {
                        host.ReleaseFallback("chroma repair");
                        chroma->repairFallbackEngaged = false;
                        chroma->repairFallbackLogged.clear();
                        chroma->lastRepairFallback.clear();
                }
	}

	// Slot 120 (2026-12-26 RELEASE): ONE colour enlargement.
	//   - "steady"   (VP-V default ON): SteadyChroma::Gpu::Module -> visible fallback to BasicChroma (Lanczos 3) -> libplacebo.
	//   - "lanczos3" (selectable):      BasicChroma::Gpu::Module  -> visible fallback to libplacebo.
	//   - "off" / Original pathway:     no pass, libplacebo runs its configured chroma_upscaler.
	// On success, outputs full-size CbCr with shift_x = shift_y = 0 and sets *b.bypassLibplaceboChromaShift = true
	// so libplacebo does NOT enlarge colour a second time.
        void Segment::ChromaUpscale(StageRun& run, pl_frame& frame)
	{
		auto setBypassShift = [&](bool v) {
                        if (run.path == Path::Main && b.bypassLibplaceboChromaShift)
				*b.bypassLibplaceboChromaShift = v;
		};
		auto engageChromaFallback = [&](const std::string& text) {
			if (!chroma->fallbackEngaged || chroma->fallbackLogged != text)
			{
				host.EngageFallback("chroma upscale", text);
				chroma->fallbackLogged = text;
				chroma->fallbackEngaged = true;
			}
		};
		auto releaseChromaFallback = [&]() {
			if (chroma->fallbackEngaged)
			{
				host.ReleaseFallback("chroma upscale");
				chroma->fallbackLogged.clear();
				chroma->fallbackEngaged = false;
			}
		};

		if (!chroma || slots().OriginalPathway())
		{
			setBypassShift(false);
			return;
		}
		const std::string mode = b.chromaUpscaleVp ? *b.chromaUpscaleVp : std::string("off");
		if (mode == "off")
		{
			releaseChromaFallback();
			chroma->lastEnlarger = "off";
			setBypassShift(false);
			return;
		}

		pl_gpu gpu = host.Gpu();
		pl_dispatch dispatch = host.Dispatch();
		if (!gpu || !dispatch)
		{
			engageChromaFallback("Chroma upscale: libplacebo (no GPU/dispatch)");
			chroma->lastEnlarger = "libplacebo-fallback";
			setBypassShift(false);
			return;
		}

		const int lumaW = (frame.num_planes > 0 && frame.planes[0].texture) ? frame.planes[0].texture->params.w : 0;
		const int lumaH = (frame.num_planes > 0 && frame.planes[0].texture) ? frame.planes[0].texture->params.h : 0;
		const int chromaW = (frame.num_planes > 1 && frame.planes[1].texture) ? frame.planes[1].texture->params.w : 0;
		const int chromaH = (frame.num_planes > 1 && frame.planes[1].texture) ? frame.planes[1].texture->params.h : 0;
		if (lumaW > 0 && lumaH > 0 && chromaW == lumaW && chromaH == lumaH)
		{
			releaseChromaFallback();
			chroma->lastEnlarger = "444-passthrough";
			setBypassShift(true);
			return;
		}

		auto tryBasicChromaFallback = [&](const std::string& reasonPrefix) -> bool {
			if (frame.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION || !pl_color_system_is_ycbcr_like(frame.repr.sys))
			{
				engageChromaFallback("Chroma upscale: libplacebo (" + reasonPrefix + "; non-YCbCr / Dolby Vision bypassed)");
				return false;
			}
			if (frame.num_planes != 2 || !frame.planes[1].texture || frame.planes[1].components != 2 ||
				lumaW <= 0 || lumaH <= 0 || chromaW <= 0 || chromaH <= 0)
			{
				engageChromaFallback("Chroma upscale: libplacebo (" + reasonPrefix + "; BasicChroma requires 2-component CbCr)");
				return false;
			}
			const int fx = (lumaW + chromaW - 1) / chromaW;
			const int fy = (lumaH + chromaH - 1) / chromaH;
			BasicChroma::Rect active{};
			if (rebaseActivePicturePx.x1 > rebaseActivePicturePx.x0 && rebaseActivePicturePx.y1 > rebaseActivePicturePx.y0)
			{
				active.x0 = (std::max)(0, static_cast<int>(std::floor(rebaseActivePicturePx.x0)));
				active.y0 = (std::max)(0, static_cast<int>(std::floor(rebaseActivePicturePx.y0)));
				active.x1 = (std::min)(lumaW, static_cast<int>(std::ceil(rebaseActivePicturePx.x1)));
				active.y1 = (std::min)(lumaH, static_cast<int>(std::ceil(rebaseActivePicturePx.y1)));
			}
			std::string gWhy;
			const BasicChroma::Geometry geom = BasicChroma::MakeGeometry(
				lumaW, lumaH, fx, fy, frame.planes[1].shift_x, frame.planes[1].shift_y, active, &gWhy);
			const std::string checkErr = BasicChroma::Check(geom);
			if (!checkErr.empty())
			{
				engageChromaFallback("Chroma upscale: libplacebo (" + reasonPrefix + "; BasicChroma: " + checkErr + ")");
				return false;
			}
			pl_tex outTex = nullptr;
			++chroma->basicCalls;
			chroma->gpuAllocated = true;
			if (!chroma->basic.Apply(gpu, dispatch, frame.planes[1].texture, geom, outTex) || !outTex)
			{
				engageChromaFallback("Chroma upscale: libplacebo (" + reasonPrefix + "; BasicChroma: " + chroma->basic.LastError() + ")");
				return false;
			}
			frame.planes[1].texture = outTex;
			frame.planes[1].shift_x = 0.0f;
			frame.planes[1].shift_y = 0.0f;
			return true;
		};

		if (mode == "lanczos3")
		{
			if (tryBasicChromaFallback("lanczos3"))
			{
				releaseChromaFallback();
				chroma->lastEnlarger = "lanczos3";
				setBypassShift(true);
			}
			else
			{
				chroma->lastEnlarger = "libplacebo-fallback";
				setBypassShift(false);
			}
			return;
		}

		// Default VP-V mode: "steady" (ENLARGE-02 section 7).
		if (frame.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION || !pl_color_system_is_ycbcr_like(frame.repr.sys))
		{
			engageChromaFallback("Chroma upscale: libplacebo (non-YCbCr / Dolby Vision bypassed)");
			chroma->lastEnlarger = "libplacebo-fallback";
			setBypassShift(false);
			return;
		}
		SteadyChroma::Gpu::Params sp;
		sp.colorDepth = frame.repr.bits.color_depth > 0 ? frame.repr.bits.color_depth : 10;
		if (rebaseActivePicturePx.x1 > rebaseActivePicturePx.x0 && rebaseActivePicturePx.y1 > rebaseActivePicturePx.y0)
		{
			sp.active.left = (std::max)(0, static_cast<int>(std::floor(rebaseActivePicturePx.x0)));
			sp.active.top = (std::max)(0, static_cast<int>(std::floor(rebaseActivePicturePx.y0)));
			sp.active.right = (std::min)(lumaW, static_cast<int>(std::ceil(rebaseActivePicturePx.x1)));
			sp.active.bottom = (std::min)(lumaH, static_cast<int>(std::ceil(rebaseActivePicturePx.y1)));
		}
		sp.hasExplicitSiting = (b.hasExplicitChromaSiting != nullptr) ? *b.hasExplicitChromaSiting : false;
		sp.vramUserId = VpSkeleton::kUserSteadyChroma;

		pl_frame outFrame{};
		++chroma->steadyCalls;
		chroma->gpuAllocated = true;
		if (chroma->steady.Apply(gpu, dispatch, frame, sp, outFrame))
		{
			// Guarantee zero shift when output chroma matches full luma size so libplacebo never enlarges twice.
			if (outFrame.num_planes >= 2 && outFrame.planes[0].texture && outFrame.planes[1].texture &&
				outFrame.planes[1].texture->params.w == outFrame.planes[0].texture->params.w &&
				outFrame.planes[1].texture->params.h == outFrame.planes[0].texture->params.h)
			{
				outFrame.planes[1].shift_x = 0.0f;
				outFrame.planes[1].shift_y = 0.0f;
				setBypassShift(true);
			}
			else
			{
				setBypassShift(false);
			}
			frame = outFrame;
			releaseChromaFallback();
			chroma->lastEnlarger = "steady";
			return;
		}

		// Visible fallback chain: STEADY -> BasicChroma (Lanczos 3) -> libplacebo.
		const std::string steadyErr = chroma->steady.LastError();
		if (tryBasicChromaFallback("STEADY failed: " + steadyErr))
		{
			engageChromaFallback("Chroma upscale: Lanczos 3 fallback (STEADY failed: " + steadyErr + ")");
			chroma->lastEnlarger = "lanczos3-fallback";
			setBypassShift(true);
		}
		else
		{
			chroma->lastEnlarger = "libplacebo-fallback";
			setBypassShift(false);
		}
	}
}
