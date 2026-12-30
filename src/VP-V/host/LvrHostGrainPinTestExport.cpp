// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// =========================================================================
// LvrHostGrainPinTestExport.cpp — Test-only Host Grain-Pin Export TU
// =========================================================================
// Purpose:
//   Isolates RunGrainPinHostForTest (and its WARP D3D11 / libplacebo device
//   and texture RAII helpers) outside LvrHostRenderEntrance.cpp so files that
//   register skeleton owner-fill callbacks never name private device handles
//   (PrivateTextureScanTests::OwnerFillsTakeNoPrivateDeviceTextures).
//
// TU Membership:
//   - Compiled STRICTLY into renderer DLLs (VPRenderer.dll / VPRendererBeta.dll)
//     via src/VP-V/build/VpvRendererCommon.items.props.
//   - NEVER compiled into VideoProcessor-Lib.lib.
// =========================================================================
#include <pch.h>

#include <VP-V/host/LvrHostInternal.h>
#include <libplacebo/dispatch.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/grain_split/P10gFacts.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

namespace
{
	struct GrainPinHostTestOut
	{
		uint32_t framesRun;
		uint32_t multiFrames;
		int32_t unknownFallbackEngaged;
		int32_t unknownAfterKnownReleased;
		int32_t secondPairGrainKnown;
		int32_t secondPairUsedRetained;
		int32_t secondPairEstimateOk;
		int32_t errStep;
		char unknownReason[128];
		char secondPairStatus[128];
		uint32_t firstSingleSeq;
		char firstSingleDiag[192];
	};
}

// Must-Fix #2 (F34 B1 / F85): test-only export driving REAL VpvHostAccess::OnEntrance AND
// VpvHostAccess::AfterRender with a synthetic 64x64 picture, real Dejudder::MotionWarp, real
// SkeletonMemo, real SourcePlanes, real VariantOwner, and real GrainLevelModule:
//   - Fails if LvrHostRenderEntrance.cpp:1602 is removed (unknownFallbackEngaged stays 0).
//   - Fails if LvrHostRenderEntrance.cpp:1596 is removed (secondPairGrainKnown / secondPairUsedRetained stay 0).
//   - Verifies 30 frames all publish Multi splitLaw.
int VpvHostAccess::RendererState::RunGrainPinHostForTest(void* outVoid, size_t outSize) noexcept
{
	if (outVoid == nullptr || outSize != sizeof(GrainPinHostTestOut))
		return -1;
	GrainPinHostTestOut* out = static_cast<GrainPinHostTestOut*>(outVoid);
	*out = GrainPinHostTestOut{};
	auto copyText = [](char(&dst)[128], const std::string& src) {
		const size_t n = (std::min)(src.size(), sizeof(dst) - 1u);
		if (n > 0)
			std::memcpy(dst, src.data(), n);
		dst[n] = '\0';
	};
	try
	{
		Vpv::Capture::RegisterSourcePlanesModule();
		Vpv::Skeleton::RegisterSkeletonModule();
		GrainSplit::Gpu::RegisterGrainSplitOwnerModule();
		GrainSplit::LevelGpu::RegisterGrainLevelModule();

		struct ScopedD3d11
		{
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			pl_renderer renderer = nullptr;
			~ScopedD3d11()
			{
				if (renderer) pl_renderer_destroy(&renderer);
				if (dispatch) pl_dispatch_destroy(&dispatch);
				if (d3d11) pl_d3d11_destroy(&d3d11);
				if (log) pl_log_destroy(&log);
			}
			bool Create()
			{
				pl_log_params lp{};
				lp.log_level = PL_LOG_ERR;
				log = pl_log_create(PL_API_VER, &lp);
				if (!log) return false;
				pl_d3d11_params dp{};
				dp.force_software = true;
				dp.allow_software = true;
				d3d11 = pl_d3d11_create(log, &dp);
				if (!d3d11 || !d3d11->gpu) return false;
				gpu = d3d11->gpu;
				dispatch = pl_dispatch_create(log, gpu);
				renderer = pl_renderer_create(log, gpu);
				return dispatch != nullptr && renderer != nullptr;
			}
		} dev;
		if (!dev.Create()) { out->errStep = 1; return -2; }

		int hostTag = 0;
		if (!VpvHostAccess::RegisterSceneTestHost(&hostTag, 24.0)) { out->errStep = 2; return -3; }
		struct ScopedHost
		{
			const void* h;
			~ScopedHost() { VpvHostAccess::UnregisterSceneTestHost(h); }
		} hostGuard{ &hostTag };

		VpvHostAccess::ImplState& s = VpvHostStore::ImplOf(&hostTag);
		if (s.pipelineSlots.OriginalPathway()) { out->errStep = 3; return -4; }

		s.vpvSettings.grainSeparation = GrainLevel::GrainSeparationMode::Full;
		s.vpvSettings.temporalDetail = "on";
		s.queueAheadCapacity.store(4, std::memory_order_release);
		s.grainSeparationHost.OnSettingsApplied(&s, s.vpvSettings, false, 4, false, nullptr);
		if (!s.grainSeparationHost.Active()) { out->errStep = 4; return -5; }

		s.d3d11 = dev.d3d11;
		s.log = dev.log;
		s.renderer = dev.renderer;
		struct ScopedHostState
		{
			VpvHostAccess::ImplState* st;
			const void* tag;
			~ScopedHostState()
			{
				if (st->dejudder) st->dejudder.reset();
				st->grainSeparationHost.Release(st, nullptr);
				Vpv::Capture::SourcePlanes::Forget(st);
				VpvHostAccess::OnGpuReleased(const_cast<void*>(tag));
				st->renderer = nullptr;
				st->d3d11 = nullptr;
				st->log = nullptr;
			}
		} stateGuard{ &s, &hostTag };

		VpvHostAccess::OnGpuCreated(&hostTag, dev.gpu, dev.d3d11->device);
		const std::shared_ptr<VpSkeleton::SkeletonMemo> realMemo = s.vectorEngine.SkeletonMemoFor(1u);
		if (!realMemo) { out->errStep = 5; return -6; }
		realMemo->SetRenderThread(std::this_thread::get_id());
		realMemo->SetGpuDispatcherPresent(true);
		realMemo->SetGpuBudget(true, uint64_t(256) << 20);

		constexpr int kW = 64;
		constexpr int kH = 64;
		constexpr int kCW = kW / 2;
		constexpr int kCH = kH / 2;
		constexpr uint32_t kMultiFramesWanted = 30u;

		const pl_fmt fmtY = pl_find_fmt(dev.gpu, PL_FMT_UNORM, 1, 16, 16,
			static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
		const pl_fmt fmtC = pl_find_fmt(dev.gpu, PL_FMT_UNORM, 2, 16, 16,
			static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
		if (!fmtY || !fmtC) { out->errStep = 6; return -7; }

		pl_tex lumaTex[3] = {};
		pl_tex chromaTex = nullptr;
		struct ScopedTexes
		{
			pl_gpu gpu;
			pl_tex* lumas;
			pl_tex* chroma;
			~ScopedTexes()
			{
				for (int i = 0; i < 3; ++i)
					if (lumas[i]) pl_tex_destroy(gpu, &lumas[i]);
				if (*chroma) pl_tex_destroy(gpu, chroma);
			}
		} texGuard{ dev.gpu, lumaTex, &chromaTex };

		std::mt19937 rng(0xB1F85A11u);
		std::normal_distribution<float> grain(0.0f, 12.0f * (1023.0f / 255.0f));
		constexpr float kTenToSixteen = 65535.0f / 1023.0f;
		for (int fi = 0; fi < 3; ++fi)
		{
			std::vector<uint16_t> y(static_cast<size_t>(kW) * kH);
			for (int row = 0; row < kH; ++row)
				for (int col = 0; col < kW; ++col)
				{
					const float base = 512.0f
						+ 114.0f * std::sin(0.15f * static_cast<float>(col)) * std::cos(0.15f * static_cast<float>(row));
					const float c10 = (std::max)(64.0f, (std::min)(940.0f, std::round(base + grain(rng))));
					y[static_cast<size_t>(row) * kW + col] = static_cast<uint16_t>(std::round(c10 * kTenToSixteen));
				}
			pl_tex_params tp{};
			tp.w = kW;
			tp.h = kH;
			tp.format = fmtY;
			tp.sampleable = true;
			tp.host_writable = true;
			tp.initial_data = y.data();
			lumaTex[fi] = pl_tex_create(dev.gpu, &tp);
			if (!lumaTex[fi]) { out->errStep = 7; return -8; }
		}
		{
			std::vector<uint16_t> uv(static_cast<size_t>(kCW) * kCH * 2u, 32768u);
			pl_tex_params tp{};
			tp.w = kCW;
			tp.h = kCH;
			tp.format = fmtC;
			tp.sampleable = true;
			tp.host_writable = true;
			tp.initial_data = uv.data();
			chromaTex = pl_tex_create(dev.gpu, &tp);
			if (!chromaTex) { out->errStep = 8; return -9; }
		}

		Dejudder::Settings ds;
		ds.estCandidates = true;
		ds.estQpel = true;
		ds.estStillZero = false;
		ds.vectorSmooth = false;
		ds.matchTolerance = 20.0f;
		s.dejudder.reset(new Dejudder::MotionWarp(dev.log, dev.gpu, ds));

		auto makePlanes = [&](uint64_t seq) -> Dejudder::Planes {
			Dejudder::Planes p;
			p.luma = lumaTex[seq % 3u];
			p.chroma = chromaTex;
			p.chromaShiftX = 1;
			p.chromaShiftY = 1;
			p.fullRange = false;
			p.sequence = seq;
			return p;
		};

		auto offerSource = [&](uint64_t seq) {
			Vpv::Capture::SourcePlaneSet sp;
			sp.seq = seq;
			sp.planes = 1;
			sp.tex[0] = lumaTex[seq % 3u];
			sp.components[0] = 1;
			sp.repr.sys = PL_COLOR_SYSTEM_BT_709;
			sp.repr.levels = PL_COLOR_LEVELS_LIMITED;
			sp.repr.bits.sample_depth = 16;
			sp.repr.bits.color_depth = 10;
			sp.repr.bits.bit_shift = 6;
			Vpv::Capture::SourcePlanes::BeginFrame(&s);
			(void)Vpv::Capture::SourcePlanes::Offer(&s, sp);
		};

		std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload> emptyPayload;
		VideoState state;
		state.valid = true;
		VideoFrame frame(nullptr, 0, 0, nullptr);
		pl_frame renderImage{};
		pl_frame target{};
		pl_frame image{};
		renderImage.num_planes = 1;
		renderImage.planes[0].texture = lumaTex[1];
		renderImage.repr.sys = PL_COLOR_SYSTEM_BT_709;
		renderImage.repr.levels = PL_COLOR_LEVELS_LIMITED;
		renderImage.repr.bits.sample_depth = 16;
		renderImage.repr.bits.color_depth = 10;
		renderImage.repr.bits.bit_shift = 6;
		renderImage.crop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };
		target.crop = renderImage.crop;
		image.crop = renderImage.crop;

		// Phase A: Matcher runs pair (1 -> 2) with NO reader publishing kP10gGrainLevel.
		// AfterRender(1) MUST engage FallbackCatalog "motion.grain_level" (fails if LvrHostRenderEntrance.cpp:1602 is removed).
		s.vpvSettings.temporalDetail = "off";
		if (auto* ownerMod = static_cast<GrainSplit::Gpu::GrainSplitOwnerModule*>(
				Vpv::Hub::ExtensionHub::Instance().Query(GrainSplit::Gpu::GrainSplitOwnerModule::kQueryId)))
		{
			(void)ownerMod->SetSingleSplitDKeepFrames(&s, 8u);
		}
		realMemo->OnSeal(1u);
		s.dejudder->SetSkeletonMemo(realMemo.get(), 2u);
		if (!s.dejudder->Estimate(makePlanes(1u), makePlanes(2u))) { out->errStep = 9; return -10; }
		++s.vectorEngine.WorkCounters().matcherEstimates;
		VpvHostAccess::OnEntrance(&hostTag, renderImage, target, image, 1u, 24.0, state, &emptyPayload, frame, // GENERAL-REF: synthetic grain-pin test export fixture rate
			VideoConversionOverride::VIDEOCONVERSION_NONE);
		VpvHostAccess::AfterRender(&hostTag, 1u, 1u, true, false, 0u);
		s.vpvSettings.temporalDetail = "on";
		out->unknownFallbackEngaged = s.fallbacks.Engaged("motion.grain_level") ? 1 : 0;
		for (const FallbackStatus::Entry& e : s.fallbacks.Entries())
		{
			if (e.id == "motion.grain_level")
			{
				copyText(out->unknownReason, e.reason);
				break;
			}
		}

		// Prime frame 1's kept D plane so frame 2 has a real back neighbour.
		offerSource(1u);
		const VpSkeleton::VariantKey dKey = GrainSplit::Gpu::SingleSplitDVariantFor(
			kW, kH, 1.0, 10, GrainSplit::Gpu::ActiveRect{}, uint8_t(0), VpSkeleton::kRangeLimited);
		if (!realMemo->Acquire(VpSkeleton::kP10dSingleSplitD, 1u, VpSkeleton::AcquireForm::Gpu, dKey).Ok())
		{
			out->errStep = 10;
			return -11;
		}

		GrainSplit::LevelGpu::GrainLevelModule* gm = GrainSplit::LevelGpu::FindGrainLevelModule();
		if (!gm) { out->errStep = 11; return -12; }
		auto zeroFlow = std::make_shared<VpComposed::Plane>();
		zeroFlow->w = 8;
		zeroFlow->h = 8;
		zeroFlow->step = 8;
		zeroFlow->srcW = kW;
		zeroFlow->srcH = kH;
		zeroFlow->dx.assign(64u, 0.0f);
		zeroFlow->dy.assign(64u, 0.0f);
		zeroFlow->trust.assign(64u, 1.0f);
		zeroFlow->unc.assign(64u, 0.0f);

		// Phase B: 30 frames (t = 2..31) through real OnEntrance + reader Acquire(kP10gGrainLevel) + AfterRender.
		VpSkeleton::SkeletonMemo emptyMemo;
		emptyMemo.SetRenderThread(std::this_thread::get_id());
		const GrainLevel::ResolvedWindow win = GrainLevel::ResolveWindow(GrainLevel::ActiveGrainTier::Full, 0, false);

		for (uint64_t t = 2u; t < 2u + kMultiFramesWanted; ++t)
		{
			renderImage.planes[0].texture = lumaTex[t % 3u];
			VpvHostAccess::OnEntrance(&hostTag, renderImage, target, image, t, 24.0, state, &emptyPayload, frame, // GENERAL-REF: synthetic grain-pin test export fixture rate
				VideoConversionOverride::VIDEOCONVERSION_NONE);
			offerSource(t);

			// Right after AfterRender(2) ran LvrHostRenderEntrance.cpp:1596, estimate pair (2 -> 3)
			// against an EMPTY memo so the ONLY way grain is known is the post-reader retained pin!
			if (t == 3u)
			{
				s.dejudder->SetSkeletonMemo(&emptyMemo, 3u);
				out->secondPairEstimateOk = s.dejudder->Estimate(makePlanes(2u), makePlanes(3u)) ? 1 : 0;
				out->secondPairGrainKnown = s.dejudder->LastGrainKnown() ? 1 : 0;
				out->secondPairUsedRetained = (s.dejudder->LastGrainStatus().find("retained") != std::string::npos) ? 1 : 0;
				copyText(out->secondPairStatus, s.dejudder->LastGrainStatus());
				s.dejudder->SetSkeletonMemo(realMemo.get(), t);
			}

			realMemo->OnSeal(t);
			const VpSkeleton::AcquireResult prevD = realMemo->Acquire(
				VpSkeleton::kP10dSingleSplitD, t - 1u, VpSkeleton::AcquireForm::Gpu, dKey);
			const GrainSplit::Gpu::SingleSplitDFrame* pdf = GrainSplit::Gpu::SingleSplitDFrameOf(prevD);
			if (!prevD.Ok() || pdf == nullptr || pdf->dTex == nullptr)
			{
				out->errStep = 12;
				return -13;
			}

			GrainSplit::LevelGpu::TemporalFrameOffer offer;
			offer.sourceHz = 24.0; // GENERAL-REF: synthetic grain-pin test export fixture rate
			offer.sourcePeriodMs = 1000.0 / 24.0;
			offer.nowMs = static_cast<double>(t) * offer.sourcePeriodMs;
			offer.queueAhead = 0;
			offer.lowLatency = false;
			offer.hasSettledWindow = true;
			offer.settledWindow = win;
			offer.engineOn = true;
			offer.pairTrusted = true;
			offer.wantPixelOutputs = true;
			// Phase A primed frame 1's kP10dSingleSplitD without running Acquire(kP10gGrainLevel, 1),
			// so seed offer.prevD on t == 2 only; frames t >= 3 exercise production GrainLevelTemporalGpu::m_prevD.
			if (t == 2u)
				offer.prevD = pdf->dTex;
			offer.prevFlow.ownedPlane = zeroFlow;
			offer.prevFlow.flowStepPx = zeroFlow->step;
			offer.prevFlow.bilinear = true;
			GrainSplit::LevelGpu::TemporalNeighbourInput nb;
			nb.dTex = pdf->dTex;
			nb.flow.ownedPlane = zeroFlow;
			nb.flow.flowStepPx = zeroFlow->step;
			nb.flow.bilinear = true;
			nb.epoch = 0;
			nb.offset = -1;
			nb.repeatFact = GrainLevel::RepeatFact::Unknown;
			nb.activeX0 = pdf->active.x0;
			nb.activeY0 = pdf->active.y0;
			nb.activeX1 = pdf->active.x1;
			nb.activeY1 = pdf->active.y1;
			nb.dPin = prevD.pin;
			offer.neighbours.push_back(std::move(nb));
			gm->OfferTemporalFrame(&s, t, offer);

			// Reader publishes kP10gGrainLevel for frame t (and latches Multi via Option B).
			const VpSkeleton::AcquireResult p10g = realMemo->Acquire(
				VpSkeleton::kP10gGrainLevel, t, VpSkeleton::AcquireForm::Gpu);
			if (!p10g.Ok()) { out->errStep = 13; return -14; }
			const VpSkeleton::FrameSplitForm form = realMemo->FrameSplitFormOf(t);
			if (form.splitLaw == VpSkeleton::kSplitLawMulti)
			{
				++out->multiFrames;
			}
			else if (out->firstSingleSeq == 0u)
			{
				out->firstSingleSeq = static_cast<uint32_t>(t);
				const std::string diag = std::string("reason=")
					+ (form.fallbackReason ? form.fallbackReason : "")
					+ " | ctrlI=" + gm->CtrlIWindowLine(&s)
					+ " | tier=" + gm->TierStatusLine(&s);
				const size_t n = (std::min)(diag.size(), sizeof(out->firstSingleDiag) - 1u);
				if (n > 0) std::memcpy(out->firstSingleDiag, diag.data(), n);
				out->firstSingleDiag[n] = '\0';
			}

			VpvHostAccess::AfterRender(&hostTag, t, t, true, false, 0u);
			if (t == 3u)
				out->unknownAfterKnownReleased = !s.fallbacks.Engaged("motion.grain_level") ? 1 : 0;
			++out->framesRun;
		}
		realMemo->ReleaseGpuSpots();
		return 1;
	}
	catch (...)
	{
		out->errStep = 99;
		return -1;
	}
}

extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboGrainPinHostForTest(void* outVoid, size_t outSize)
{
	return VpvHostAccess::RendererState::RunGrainPinHostForTest(outVoid, outSize);
}
