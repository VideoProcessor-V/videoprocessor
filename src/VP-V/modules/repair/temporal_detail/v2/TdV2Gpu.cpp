// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Out-of-line implementations for TdV2Gpu.h.
//
// TABLE OF CONTENTS (see temporal_detail/v2/README.md for preset matrix & calling guide):
//   - Detail namespace (format/upload/download helpers, BuildArenaRequests)
//   - TdV2GpuEngine lifecycle, VRAM estimators, ArenaRequestsForConfig, HasReleasableGpuResources / Release
//   - ProcessFrameGpu() zero-copy entry point & CPU ProcessFrame() wrapper
//   - ExecuteGpuCore():
//       PASS 1A          : Camera-relative motion gate + trajectory silhouette dilation + FB occlusion gate
//       PASS 1B + 1C     : Reverse-order warp (k = K-1..0, optional R16 norm16 & BandRingCache) + band split
//       PASS 1-ANC/DRIFT : Anchored carry held-out & kDrift audit
//       PASS 2A          : Coalesced 16x16 LDS cell-moment reduction + focus guard
//       PASS 2-EB        : Band-pooled Torben median + centered tau^2 EB prior
//       PASS 2B          : Band-dependent merge + EB shrinkage + active-set KxK solve + td.maps
//       PASS 3A / 3B     : Spatial/edge-aware blend + Huber + Parseval bound + optional 8x8 DCT POCS
//       PASS 4 / 4B / 5  : Algebraic 2-blur/1-blur fused apply + Layer-4 TdGuardPort + smooth guard + counters
//   - EnsurePrivateScratch(), ComputeQualityEvidenceGpu(), anchor helpers
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>

namespace TdV2
{
namespace Gpu
{
	bool TdV2GpuEngine::ProcessFrameGpu(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const GpuFrameInput& in,
		GpuFrameOutput& out,
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
		StandInRegistry* standIns)
	{
		out.cellsW = 0;
		out.cellsH = 0;
		out.activeRefCount = 0;
		out.dispatchCount = 0;
		out.guardViolationCells = 0;
		out.guardUnreachableCells = 0;
		out.focusVetoCells = 0;
		out.faceMaskedCells = 0;
		out.nonFiniteCells = 0;
		out.a2InvalidCells = 0;
		out.singularCells = 0;
		out.singleRefA2Cells = 0;
		out.motionStandInRefs = 0;
		out.borderBilinearPixels = 0;
		out.bandRingServedRefs = 0;
		out.bandRingWarpFallbackRefs = 0;
		out.tdMapsResidualSaturatedCells = 0;
		out.carryUsed = false;
		out.carryReset = false;
		out.scratchShort = false;
		out.usedExternalBandMemo = false;
		out.externalBandMemoRejected = false;
		out.succeeded = false;
		out.lastError.clear();
		out.tdMaps.clear();

		lastDispatchCount_ = 0;
		scratchShort_ = false;
		lastError_.clear();
		lastLumaActiveRefCount_ = 0;
		lastLumaRefRoles_[0] = -1;
		lastLumaRefRoles_[1] = -1;
		lastLumaRefRoles_[2] = -1;
		lastLumaFocusMapValid_ = false;

		if (gpu != nullptr && ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);

		// Mode::Off -> reset any stale carry so Off->On never blends stale history, ZERO GPU dispatches.
		if (!cfg_.IsEnabled())
		{
			if (hasCarry_)
			{
				ResetCarry(gpu);
				out.carryReset = true;
			}
			if (in.w > 0 && in.h > 0)
			{
				const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
				out.cellsW = (in.w + cellPx - 1) / cellPx;
				out.cellsH = (in.h + cellPx - 1) / cellPx;
			}
			out.succeeded = true;
			return true;
		}

		auto failVisible = [&](const std::string& msg, StandInKind kind) -> bool
		{
			lastError_ = msg;
			out.lastError = msg;
			out.succeeded = false;
			++failures_;
			if (standIns != nullptr)
				standIns->Engage(kind, msg.c_str());
			return false;
		};

		if (in.w <= 0 || in.h <= 0 || in.receivedYTex == nullptr)
			return failVisible("TdV2GpuEngine::ProcessFrameGpu invalid dimensions or null receivedYTex", StandInKind::GpuDispatchFailed);

		const int w = in.w;
		const int h = in.h;
		const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
		out.cellsW = (w + cellPx - 1) / cellPx;
		out.cellsH = (h + cellPx - 1) / cellPx;
		const size_t numCells = static_cast<size_t>(out.cellsW) * static_cast<size_t>(out.cellsH);

		if (gpu == nullptr || dispatch == nullptr)
			return failVisible("TdV2GpuEngine::ProcessFrameGpu null pl_gpu or pl_dispatch", StandInKind::GpuDispatchFailed);
		if (ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);
		ownerGpu_ = gpu;

		if (!(PeakCodeForBits(cfg_.sourceBits) > 0.0) || !in.psdShape.IsValid())
		{
			ResetCarry(gpu);
			out.carryReset = true;
			out.nonFiniteCells = numCells;
			return failVisible(
				!(PeakCodeForBits(cfg_.sourceBits) > 0.0)
					? "TdV2GpuEngine::ProcessFrameGpu invalid sourceBits"
					: "TdV2GpuEngine::ProcessFrameGpu invalid/non-finite psdShape",
				StandInKind::NonFiniteClosure);
		}

		if (cfg_.enableLongAnchor && standIns != nullptr)
			standIns->Engage(StandInKind::LongPairDrift, "enableLongAnchor requested; 1-session long pair pending");

		const bool hasClean = (in.hasCleanSplit && in.cleanYTex != nullptr);
		const bool hasDistinctRecScale = std::isfinite(in.receivedInputCodeScale) && (in.receivedInputCodeScale > 0.0);
		pl_tex curCleanTex = (hasClean || (hasDistinctRecScale && in.cleanYTex != nullptr)) ? in.cleanYTex : in.receivedYTex;

		// H6: Strict GPU input/output aliasing check across BOTH seed/cut AND active paths!
		// Never allow the same pl_tex to bind as both sampled input and storage output (prevents D3D11 SRV/UAV unbind
		// and Vulkan cross-workgroup halo races). Also reject distinct output targets aliasing each other.
		{
			const pl_tex inputs[] = {
				in.receivedYTex,
				in.cleanYTex,
				in.prevPeak.cleanTex,
				in.nextPeak.cleanTex,
				in.prevPeak2.cleanTex,
				in.codecModelPbTex,
				in.curLowBandTex,
				carryCleanTex_,
				anchorCleanTex_,
				in.motionVecTex,
				in.motionMetaTex,
				in.cellPriorTex,
				in.faceMaskTex,
				in.fastObjectMaskTex,
				in.regionFocusTex,
				in.regionPriorsTex,
				in.edgeMapTex
			};
			const pl_tex outputs[] = {
				out.outputYTex,
				out.outputCleanTex,
				out.tdDeltaTex,
				out.tdMapsTex,
				out.diagFlagsTex,
				out.guardCellTex,
				out.warpDiagTex,
				out.lumaFocusMapTex,
				out.lumaCellWeightsTex,
				out.lumaCellDiagCTex,
				out.lumaMotionGateTex
			};
			for (pl_tex inT : inputs)
			{
				if (inT == nullptr)
					continue;
				for (pl_tex outT : outputs)
				{
					if (outT != nullptr && inT == outT)
						return failVisible("TdV2GpuEngine::ProcessFrameGpu input/output texture aliasing forbidden", StandInKind::GpuInputOutputAlias);
				}
			}
			const size_t nOut = sizeof(outputs) / sizeof(outputs[0]);
			for (size_t i = 0; i < nOut; ++i)
			{
				if (outputs[i] == nullptr)
					continue;
				for (size_t j = i + 1; j < nOut; ++j)
				{
					if (outputs[j] != nullptr && outputs[i] == outputs[j])
						return failVisible("TdV2GpuEngine::ProcessFrameGpu output/output texture aliasing forbidden", StandInKind::GpuInputOutputAlias);
				}
			}
		}

		// H5 & GPU Hygiene: validate exact dimensions on EVERY caller-supplied GPU input & output texture!
		auto checkTexDim = [](pl_tex tex, int ew, int eh) -> bool
		{
			return tex == nullptr || (tex->params.w == ew && tex->params.h == eh);
		};
		if (!checkTexDim(in.receivedYTex, w, h))
			return failVisible("TdV2GpuEngine::ProcessFrameGpu receivedYTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if (curCleanTex != in.receivedYTex && !checkTexDim(curCleanTex, w, h))
			return failVisible("TdV2GpuEngine::ProcessFrameGpu cleanYTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if (!checkTexDim(in.prevPeak.cleanTex, w, h))
			return failVisible("TdV2GpuEngine::ProcessFrameGpu prevPeak.cleanTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if (!checkTexDim(in.nextPeak.cleanTex, w, h))
			return failVisible("TdV2GpuEngine::ProcessFrameGpu nextPeak.cleanTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if (!checkTexDim(in.prevPeak2.cleanTex, w, h))
			return failVisible("TdV2GpuEngine::ProcessFrameGpu prevPeak2.cleanTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if (!checkTexDim(in.codecModelPbTex, w, h))
			return failVisible("TdV2GpuEngine::ProcessFrameGpu codecModelPbTex dimension mismatch", StandInKind::GpuDispatchFailed);
		pl_tex effCurLowBandTex = in.curLowBandTex;
		if (in.curLowBandTex != nullptr)
		{
			const pl_tex_params& mp = in.curLowBandTex->params;
			const bool fmtOk = (mp.sampleable && mp.format != nullptr &&
			                    mp.format->type == PL_FMT_FLOAT && mp.format->num_components >= 1);
			const int wHalfCheck = (w + 1) / 2;
			const int hHalfCheck = (h + 1) / 2;
			const bool halfSplitActive = Detail::UseCompactHalfLow(cfg_);
			const bool dimFull = (mp.w == w && mp.h == h);
			const bool dimHalf = (cfg_.preset == Preset::RealTime && mp.w == wHalfCheck && mp.h == hHalfCheck);
			if (!fmtOk || !(dimFull || dimHalf))
			{
				out.externalBandMemoRejected = true;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::BandMemoW2, "TdV2GpuEngine::ProcessFrameGpu curLowBandTex invalid dimensions or format");
				return failVisible("TdV2GpuEngine::ProcessFrameGpu curLowBandTex invalid dimensions or format (expected sampleable float w x h, or wHalf x hHalf in RealTime)", StandInKind::GpuDispatchFailed);
			}
			if (halfSplitActive && !dimHalf)
			{
				// TD-AUDIT-M1: RealTime compact half-res bands require wHalf x hHalf curLowBandTex (HalfSigma(2.5));
				// bypass mismatched full-res w x h memo cleanly to native half-res runBandDecomp with visible BandMemoW2!
				effCurLowBandTex = nullptr;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::BandMemoW2, "TdV2GpuEngine::ProcessFrameGpu full-res curLowBandTex bypassed in RealTime (requires wHalf x hHalf)");
			}
			else if (!halfSplitActive && !dimFull)
			{
				// SC-05 disabled: full-res band split cannot directly consume half-res memo; bypass cleanly with visible BandMemoW2!
				effCurLowBandTex = nullptr;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::BandMemoW2, Detail::HalfResMemoBypassReason());
			}
		}
		if ((in.motionVecTex != nullptr) != (in.motionMetaTex != nullptr))
			return failVisible("TdV2GpuEngine::ProcessFrameGpu partial prepacked motion (motionVecTex and motionMetaTex must both be supplied)", StandInKind::GpuDispatchFailed);
		if (!checkTexDim(in.motionVecTex, 3 * out.cellsW, out.cellsH))
			return failVisible("TdV2GpuEngine::ProcessFrameGpu motionVecTex dimension mismatch (expected 3*cellsW x cellsH)", StandInKind::GpuDispatchFailed);
		if (!checkTexDim(in.motionMetaTex, 3 * out.cellsW, out.cellsH))
			return failVisible("TdV2GpuEngine::ProcessFrameGpu motionMetaTex dimension mismatch (expected 3*cellsW x cellsH)", StandInKind::GpuDispatchFailed);
		if (!checkTexDim(in.cellPriorTex, out.cellsW, out.cellsH))
			return failVisible("TdV2GpuEngine::ProcessFrameGpu cellPriorTex dimension mismatch (expected cellsW x cellsH)", StandInKind::GpuDispatchFailed);
		if (!checkTexDim(in.faceMaskTex, out.cellsW, out.cellsH))
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::FaceMaskSizeMismatch, "TdV2GpuEngine::ProcessFrameGpu faceMaskTex dimension mismatch (expected cellsW x cellsH)");
			return failVisible("TdV2GpuEngine::ProcessFrameGpu faceMaskTex dimension mismatch (expected cellsW x cellsH)", StandInKind::GpuDispatchFailed);
		}
		if (!checkTexDim(in.regionFocusTex, out.cellsW, out.cellsH))
			return failVisible("TdV2GpuEngine::ProcessFrameGpu regionFocusTex dimension mismatch (expected cellsW x cellsH)", StandInKind::GpuDispatchFailed);
		if (!checkTexDim(in.regionPriorsTex, out.cellsW, out.cellsH))
			return failVisible("TdV2GpuEngine::ProcessFrameGpu regionPriorsTex dimension mismatch (expected cellsW x cellsH)", StandInKind::GpuDispatchFailed);
		if (!checkTexDim(in.edgeMapTex, w, h))
			return failVisible("TdV2GpuEngine::ProcessFrameGpu edgeMapTex dimension mismatch (expected w x h)", StandInKind::GpuDispatchFailed);
		if (!checkTexDim(out.outputYTex, w, h) || !checkTexDim(out.outputCleanTex, w, h) || !checkTexDim(out.tdDeltaTex, w, h) ||
		    !checkTexDim(out.tdMapsTex, out.cellsW, 3 * out.cellsH) || !checkTexDim(out.diagFlagsTex, out.cellsW, out.cellsH) ||
		    !checkTexDim(out.guardCellTex, out.cellsW, out.cellsH) || !checkTexDim(out.warpDiagTex, out.cellsW, out.cellsH) ||
		    !checkTexDim(out.lumaFocusMapTex, out.cellsW, out.cellsH) ||
		    !checkTexDim(out.lumaCellWeightsTex, 3 * out.cellsW, out.cellsH) ||
		    !checkTexDim(out.lumaCellDiagCTex, 3 * out.cellsW, out.cellsH) ||
		    !checkTexDim(out.lumaMotionGateTex, 3 * out.cellsW, out.cellsH))
		{
			return failVisible("TdV2GpuEngine::ProcessFrameGpu output texture dimension mismatch", StandInKind::GpuDispatchFailed);
		}
		lastLumaFocusMapValid_ = false;
		// C21: Reject mismatched caller tdMapsTex format visibly (strict kTdMapsTexFormat / RGBA16F contract).
		if (out.tdMapsTex != nullptr && !Detail::IsTdMapsFormat(out.tdMapsTex))
		{
			return failVisible("TdV2GpuEngine::ProcessFrameGpu out.tdMapsTex format mismatch (expected kTdMapsTexFormat)", StandInKind::GpuDispatchFailed);
		}

		bool fadeNonFinite = false;
		const double effFadeKeep = ResolveFadeKeep(in.fadeKeep, fadeNonFinite);
		if (fadeNonFinite)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine::ProcessFrameGpu non-finite fadeKeep; failing closed to 0.0");
			out.nonFiniteCells = numCells;
		}
		const bool isFadeActive = (effFadeKeep > 0.0 && effFadeKeep < 1.0);
		const bool effectiveCut = in.isCutOrSpanInvalid || (effFadeKeep <= 0.0);

		const bool curAliasesRec = (curCleanTex == in.receivedYTex);
		const double rawInCodeScale = (std::isfinite(in.inputCodeScale) && in.inputCodeScale > 0.0) ? in.inputCodeScale : 1.0;
		const bool hasExtRef = (in.prevPeak.cleanTex != nullptr || in.nextPeak.cleanTex != nullptr || in.prevPeak2.cleanTex != nullptr);
		if (hasDistinctRecScale && curAliasesRec && hasExtRef &&
		    (in.inputCodeAffine || (std::fabs(rawInCodeScale - 1.0) > 1e-9 && std::fabs(rawInCodeScale - in.receivedInputCodeScale) > 1e-9)))
		{
			return failVisible("TdV2GpuEngine::ProcessFrameGpu external ref code scale conflicts with non-split receivedInputCodeScale",
			                   StandInKind::GpuDispatchFailed);
		}
		const double effInCodeScale = (curAliasesRec && hasDistinctRecScale)
			? in.receivedInputCodeScale
			: rawInCodeScale;
		const bool effInCodeAffine = in.inputCodeAffine && !(hasDistinctRecScale && curAliasesRec);
		const double effOutCodeScale = (std::isfinite(in.outputCodeScale) && in.outputCodeScale > 0.0) ? in.outputCodeScale : 1.0;
		const bool seedUseInScale = (std::fabs(effInCodeScale - 1.0) > 1e-9);
		const bool seedUseInAffine = effInCodeAffine;
		const bool seedUseRecScale = hasDistinctRecScale;
		const bool seedUseOutScale = (std::fabs(effOutCodeScale - 1.0) > 1e-9);
		const float uSeedInScale = static_cast<float>(effInCodeScale);
		const float uSeedRecScale = seedUseRecScale ? static_cast<float>(in.receivedInputCodeScale) : 1.0f;
		const float uSeedOutScale = static_cast<float>(effOutCodeScale);
		auto getSeedStaticGeom = [&]() -> const std::string&
		{
			const SeedHeaderKey sk{ w, h, out.cellsW, out.cellsH, cellPx, seedUseInScale, seedUseInAffine, seedUseRecScale, seedUseOutScale };
			if (!seedHeaderCache_.valid || !(seedHeaderCache_.key == sk))
			{
				seedHeaderCache_.Clear();
				seedHeaderCache_.valid = true;
				seedHeaderCache_.key = sk;
				seedHeaderCache_.staticGeom = Detail::StaticGeomDefines(w, h, out.cellsW, out.cellsH, cellPx);
			}
			return seedHeaderCache_.staticGeom;
		};
		auto getSeedCopyHdr = [&](bool hasCarry, bool hasCleanOut, bool hasOutY, bool hasDelta, bool distinctRec) -> const std::string&
		{
			const std::string& sg = getSeedStaticGeom();
			const size_t idx = (hasCarry ? 1u : 0u) | (hasCleanOut ? 2u : 0u) | (hasOutY ? 4u : 0u) |
			                   (hasDelta ? 8u : 0u) | (distinctRec ? 16u : 0u);
			std::string& slot = seedHeaderCache_.seedCopyHdr[idx];
			if (slot.empty())
			{
				slot = sg;
				slot += VpvGpu::DefineInt("TD_SEED_HAS_CARRY", hasCarry ? 1 : 0);
				slot += VpvGpu::DefineInt("TD_SEED_HAS_CLEAN", hasCleanOut ? 1 : 0);
				slot += VpvGpu::DefineInt("TD_SEED_HAS_OUT_Y", hasOutY ? 1 : 0);
				slot += VpvGpu::DefineInt("TD_SEED_HAS_DELTA", hasDelta ? 1 : 0);
				slot += VpvGpu::DefineInt("TD_SEED_DISTINCT_REC", distinctRec ? 1 : 0);
				if (seedUseInScale)
				{
					slot += VpvGpu::DefineInt("TD_IN_CODE_SCALE", 1);
					if (!seedUseInAffine)
						slot += VpvGpu::DefineInt("TD_IN_CODE_NO_ZERO", 1);
				}
				if (seedUseRecScale && distinctRec)
					slot += VpvGpu::DefineInt("TD_REC_CODE_SCALE", 1);
				if (seedUseOutScale)
					slot += VpvGpu::DefineInt("TD_OUT_CODE_SCALE", 1);
				slot += Shaders::kCoreHelpers;
			}
			return slot;
		};

		// H6: Shared zero-carry passthrough helper for s3.5 isResync / isFlash (ZERO 33.2 MiB dummySampledTex_[3] bloat,
		// strict VpvGpu::Pass error check, honest dispatchCount, and clean zeroing of caller cell-grid targets!).
		auto runZeroCarryPassthrough = [&](const char* passName) -> bool
		{
			const pl_fmt fmtRG32Z = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32Z = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
			const pl_fmt fmtTdMapsZ = VpSkeleton::PlTexBackend::FindFormat(gpu, kTdMapsTexFormat);
			int nDisp = 0;
			const bool copyClean = (out.outputCleanTex != nullptr);
			const bool copyOutY = cfg_.ModifiesPixels() && (out.outputYTex != nullptr);
			const bool zeroDelta = (out.tdDeltaTex != nullptr);
			if (copyClean || copyOutY || zeroDelta)
			{
				const bool distinctRec = copyOutY && (curCleanTex != in.receivedYTex);
				const std::string& hdr = getSeedCopyHdr(false, copyClean, copyOutY, zeroDelta, distinctRec);
				pl_shader_desc d[5]{};
				int nd = 0;
				d[nd++] = VpvGpu::Sampled("src_clean", curCleanTex);
				if (distinctRec) d[nd++] = VpvGpu::Sampled("src_rec", in.receivedYTex);
				if (copyClean) d[nd++] = VpvGpu::Storage("dst_clean", out.outputCleanTex);
				if (copyOutY) d[nd++] = VpvGpu::Storage("dst_out_y", out.outputYTex);
				if (zeroDelta) d[nd++] = VpvGpu::Storage("dst_delta", out.tdDeltaTex);
				pl_shader_var sv[3]{};
				int nsv = 0;
				if (seedUseInScale) sv[nsv++] = VpvGpu::Var("u_in_code_scale", &uSeedInScale);
				if (seedUseRecScale && distinctRec) sv[nsv++] = VpvGpu::Var("u_rec_code_scale", &uSeedRecScale);
				if (seedUseOutScale) sv[nsv++] = VpvGpu::Var("u_out_code_scale", &uSeedOutScale);
				if (!VpvGpu::Pass(dispatch, passName, hdr, Shaders::kPassSeedCopy,
				                  d, nd, nsv > 0 ? sv : nullptr, nsv, Detail::GroupsFor(w, 16), Detail::GroupsFor(h, 16), 0, 16, 16))
				{
					return failVisible("TdV2GpuEngine::ProcessFrameGpu resync/flash passthrough dispatch failed", StandInKind::GpuDispatchFailed);
				}
				++nDisp;
			}
			const bool zeroMaps = (out.tdMapsTex != nullptr);
			const bool zeroDiag = (out.diagFlagsTex != nullptr);
			const bool zeroGuard = (out.guardCellTex != nullptr);
			const bool zeroWarp = (out.warpDiagTex != nullptr);
			if ((zeroMaps || zeroDiag || zeroGuard || zeroWarp) && fmtRG32Z && fmtRGBA32Z && fmtTdMapsZ)
			{
				pl_tex dMaps = zeroMaps ? out.tdMapsTex : outTdMapsTex_;
				pl_tex dDiag = zeroDiag ? out.diagFlagsTex : outDiagFlagsTex_;
				pl_tex dGuard = zeroGuard ? out.guardCellTex : outGuardCellTex_;
				pl_tex dWarp = zeroWarp ? out.warpDiagTex : outWarpDiagTex_;
				if (!dMaps && !Detail::EnsureTex(gpu, outTdMapsTex_, out.cellsW, 3 * out.cellsH, fmtTdMapsZ, true, true, false, true))
					return failVisible("TdV2GpuEngine resync/flash tdMaps alloc failed", StandInKind::GpuDispatchFailed);
				if (!dMaps) dMaps = outTdMapsTex_;
				if (!dDiag && !Detail::EnsureTex(gpu, outDiagFlagsTex_, out.cellsW, out.cellsH, fmtRGBA32Z, true, true, false, true))
					return failVisible("TdV2GpuEngine resync/flash diag alloc failed", StandInKind::GpuDispatchFailed);
				if (!dDiag) dDiag = outDiagFlagsTex_;
				if (!dGuard && !Detail::EnsureTex(gpu, outGuardCellTex_, out.cellsW, out.cellsH, fmtRG32Z, true, true, false, true))
					return failVisible("TdV2GpuEngine resync/flash guard alloc failed", StandInKind::GpuDispatchFailed);
				if (!dGuard) dGuard = outGuardCellTex_;
				if (!dWarp && !Detail::EnsureTex(gpu, outWarpDiagTex_, out.cellsW, out.cellsH, fmtRG32Z, true, true, false, true))
					return failVisible("TdV2GpuEngine resync/flash warpDiag alloc failed", StandInKind::GpuDispatchFailed);
				if (!dWarp) dWarp = outWarpDiagTex_;
				const float uZM = zeroMaps ? 1.0f : 0.0f, uZD = zeroDiag ? 1.0f : 0.0f;
				const float uZG = zeroGuard ? 1.0f : 0.0f, uZW = zeroWarp ? 1.0f : 0.0f, uLG = 0.0f;
				pl_shader_desc dz[4] = {
					VpvGpu::Storage("dst_td_maps", dMaps),
					VpvGpu::Storage("dst_diag", dDiag),
					VpvGpu::Storage("dst_guard", dGuard),
					VpvGpu::Storage("dst_warp_diag", dWarp)
				};
				pl_shader_var vz[5] = {
					VpvGpu::Var("u_zero_maps", &uZM), VpvGpu::Var("u_zero_diag", &uZD),
					VpvGpu::Var("u_zero_guard", &uZG), VpvGpu::Var("u_zero_warp_diag", &uZW),
					VpvGpu::Var("u_maps_light_gain", &uLG)
				};
				if (!VpvGpu::Pass(dispatch, "td_v2_p0_zero_cells",
				                  getSeedStaticGeom(),
				                  Shaders::kPassSeedZeroCells, dz, 4, vz, 5,
				                  Detail::GroupsFor(out.cellsW, 8), Detail::GroupsFor(out.cellsH, 8), 0, 8, 8))
				{
					return failVisible("TdV2GpuEngine resync/flash zero-cells dispatch failed", StandInKind::GpuDispatchFailed);
				}
				++nDisp;
			}
			if (out.lumaFocusMapTex != nullptr)
			{
				const float neutralFocus[4] = { 0.0f, 1.0f, 0.0f, 0.0f };
				pl_tex_clear(gpu, out.lumaFocusMapTex, neutralFocus);
			}
			out.dispatchCount = nDisp;
			lastDispatchCount_ = nDisp;
			out.tdMaps.assign(numCells, TdMapsView::Block{});
			out.succeeded = true;
			return true;
		};

		// s3.5 Resync / Discontinuity / Seek: full cold-start flush WITHOUT seeding frame 0!
		if (in.isResync)
		{
			ResetCarry(gpu);
			out.carryReset = true;
			out.resyncReset = true;
			if (in.seq != kInvalidBandRingSeq)
			{
				hasLastSeq_ = true;
				lastSeq_ = in.seq;
			}
			return runZeroCarryPassthrough("td_v2_p0_resync_pass");
		}

		const bool isAuxLumaPass = (in.seq == kInvalidBandRingSeq);

		// s3.5 Flash / Strobe (P4): preserve pre-flash bank, carry, & bandRing untouched; abstain cleanly (K = 0)!
		if (in.isFlash && !effectiveCut)
		{
			out.flashAbstained = true;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::FlashFrameAbstained, "TdV2GpuEngine::ProcessFrameGpu P4 flash abstained (K=0, bank preserved)");
			if (hasAnchor_ && !in.isPulldownRepeat && !isAuxLumaPass)
			{
				++anchorAgeFrames_;
				// PROD-9.5: Flash abstains without advancing stepCameraHomography; break the composed anchor homography
				// chain so post-flash frames never reuse stale pre-flash H_{cur->anchor}!
				BreakAnchorHomographyOnFlash(anchorHomography_);
			}
			if (!isAuxLumaPass)
			{
				hasLastSeq_ = true;
				lastSeq_ = in.seq;
			}
			return runZeroCarryPassthrough("td_v2_p0_flash_pass");
		}

		// H6: Gate seq/dim discontinuity on (hasCarry_ || hasAnchor_) so anchor-only frames reset cleanly too!
		// AUD-05: Never reset carry/anchor on an auxiliary perPictureOnly pass or same-seq cadence/pulldown repeat.
		const ActiveRect effActive = in.activeRect.Empty()
			? ActiveRect::Full(w, h)
			: in.activeRect.ClampedTo(w, h);
		const bool allowRepeatSameSeq = in.isPulldownRepeat && hasLastSeq_ && (in.seq == lastSeq_);
		const bool seqDiscontinuous = !isAuxLumaPass && !allowRepeatSameSeq &&
			(hasCarry_ || hasAnchor_) && hasLastSeq_ &&
			!(in.seq == 0 && lastSeq_ == 0) &&
			(in.seq != lastSeq_ + 1);
		const bool dimChanged = (hasCarry_ && (carryW_ != w || carryH_ != h)) ||
		                        (hasAnchor_ && (anchorW_ != w || anchorH_ != h)) ||
		                        (lastProcessedW_ > 0 && (lastProcessedW_ != w || lastProcessedH_ != h));
		const bool activeChanged = !isAuxLumaPass && (
			(hasCarry_ && !(carryActive_ == effActive)) ||
			(hasAnchor_ && !(anchorActive_ == effActive)) ||
			(!lastProcessedActive_.Empty() && !(lastProcessedActive_ == effActive)));
		if (effectiveCut || seqDiscontinuous || dimChanged || activeChanged)
		{
			ResetCarry(gpu);
			out.carryReset = true;
		}
		if (isFadeActive && cfg_.enableDpbDetailBankV2 && standIns != nullptr)
			standIns->Engage(StandInKind::CadenceSuspendedFade, "TdV2GpuEngine::ProcessFrameGpu U7 fade active (bank frozen)");
		if (in.isPulldownRepeat)
			out.pulldownRepeatSkipped = true;

		if (!hasClean && standIns != nullptr)
			standIns->Engage(StandInKind::P10gGrainSeparator, "no upstream P10g split supplied");

		// P-TD C8/C8b (owner 12-05 O2): no upstream split -> receivedY (grain included) is NOT written to carry/anchor/bank,
		// the existing carry is invalidated and the fine band stays untouched (per-frame L+M-only).
		const bool carryWritesAllowed = hasClean && !isAuxLumaPass;
		if (!hasClean)
		{
			out.noSplitFineBandUntouched = true;
			if (!isAuxLumaPass && !in.isPulldownRepeat)
			{
				hasCarry_ = false;
				carrySeq_ = kInvalidBandRingSeq;
			}
			if (standIns != nullptr)
			{
				standIns->Engage(StandInKind::NoSplitFineBandUntouched, "TdV2GpuEngine::ProcessFrameGpu no split: fine band untouched; low and middle bands are still averaged");
				standIns->Engage(StandInKind::NoSplitCarryAndBankSkipped, "TdV2GpuEngine::ProcessFrameGpu no split: carry/bank skipped");
			}
		}

		const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		const pl_fmt fmtTdMaps = VpSkeleton::PlTexBackend::FindFormat(gpu, kTdMapsTexFormat);
		if (!fmtR32 || !fmtRG32 || !fmtRGBA32 || !fmtTdMaps)
		{
			ResetCarry(gpu);
			out.carryReset = true;
			return failVisible("TdV2GpuEngine::ProcessFrameGpu required texture formats unsupported", StandInKind::GpuDispatchFailed);
		}

		const bool hasPrepackedMotion = (in.motionVecTex != nullptr && in.motionMetaTex != nullptr);
		std::array<ActiveRefSpec, kMaxGpuRefs> refSpecs{};
		int refCount = 0;

		auto tryAddGpuRef = [&](pl_tex refTex, bool useCarry, int motionSlot, int refRole, const CellMotionField* mf, bool exactCopy,
		                        const Homography3x3& camH = Homography3x3{},
		                        const std::vector<double>* focusConf = nullptr,
		                        uint64_t cleanSeq = kInvalidBandRingSeq,
		                        int frameSpan = 1) -> bool
		{
			if (!useCarry)
			{
				if (refTex == nullptr)
					return false;
			}
			else if (!hasCarry_ || carryW_ != w || carryH_ != h || carryCleanTex_ == nullptr)
			{
				return false;
			}
			if (refCount >= kMaxGpuRefs)
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::TierSteppedDown, "TdV2GpuEngine 3-ref slot cap: 4th ref omitted");
				return false;
			}

			ActiveRefSpec spec;
			spec.gpuCleanTex = useCarry ? carryCleanTex_ : refTex;
			spec.cleanSeq = cleanSeq;
			spec.useGpuCarry = useCarry;
			spec.motionSlot = motionSlot;
			spec.refRole = refRole;
			spec.frameSpan = NormalizeFrameSpan(frameSpan);
			spec.isExactCopy = exactCopy;
			spec.cameraHomography = camH;
			spec.focusConfidence = focusConf;

			if (hasPrepackedMotion)
			{
				spec.cpuMotionOverriddenByPrepacked = (mf != nullptr);
			}
			else
			{
				if (mf == nullptr)
				{
					// H9 (plan s1.2 L108 L4): NEVER synthesize whole-frame Still blend when motion field is missing!
					++out.motionStandInRefs;
					if (standIns != nullptr)
					{
						standIns->Engage(StandInKind::MissingMotionNoWholeBlend, "null motion field; ref skipped (no whole-frame Still blend)");
						standIns->Engage(StandInKind::MotionFieldStandIn, "null motion field; ref skipped");
					}
					return false;
				}
				else if (!mf->IsWellFormed(out.cellsW, out.cellsH))
				{
					++out.motionStandInRefs;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::MotionFieldStandIn, "dimension-mismatched motion field; ref rejected");
					return false;
				}
				else
				{
					spec.motion = mf;
				}
			}
			refSpecs[static_cast<size_t>(refCount++)] = spec;
			return true;
		};

		auto pickUnusedSlot = [&](int preferred0, int preferred1, int preferred2) -> int
		{
			const int prefs[3] = { preferred0, preferred1, preferred2 };
			for (int s : prefs)
			{
				bool used = false;
				for (int ri = 0; ri < refCount; ++ri)
					if (refSpecs[static_cast<size_t>(ri)].motionSlot == s) { used = true; break; }
				if (!used) return s;
			}
			return preferred0;
		};

		int anchoredCarryRefIdx = -1;
		const int maxAnchorAge = cfg_.enableDpbDetailBankV2
			? (cfg_.maxDpbBankAgeFrames > 0 ? cfg_.maxDpbBankAgeFrames : 4 * kContractBackRefs)
			: (cfg_.maxAnchorAgeFrames > 0 ? cfg_.maxAnchorAgeFrames : kContractBackRefs);
		if (hasAnchor_ && (anchorAgeFrames_ > maxAnchorAge || anchorW_ != w || anchorH_ != h || !(anchorActive_ == effActive)))
		{
			hasAnchor_ = false;
			anchorW_ = 0;
			anchorH_ = 0;
			anchorActive_ = ActiveRect{};
			anchorAgeFrames_ = 0;
			anchorHomography_ = Homography3x3{};
		}

		// Pass 3C / PROD-9.5: Compose single-resample camera homography H_{cur->key} on unique non-repeat frames;
		// any missing/invalid/singular step invalidates the chain cleanly until re-anchor.
		const ActiveRect effActCovGpu = in.activeRect.Empty() ? ActiveRect::Full(w, h) : in.activeRect.ClampedTo(w, h);
		if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking &&
		    hasAnchor_ && !in.isPulldownRepeat)
		{
			if (!AdvanceAnchorHomography(anchorHomography_, in.stepCameraHomography, anchorAgeFrames_,
			                             effActCovGpu.x0, effActCovGpu.y0, effActCovGpu.x1, effActCovGpu.y1) &&
			    standIns != nullptr)
			{
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine composed anchorHomography degenerate/non-finite");
			}
		}

		// Pass 3A adaptive-K & budget-protection controller (HIGH-3: 1:1 CPU parity on covMf, camera-relative speed & enableHardFbOcclusionGate!).
		double activeTileFracGpu = 1.0;
		if (in.activeTileFractionOverride >= 0.0 && std::isfinite(in.activeTileFractionOverride))
		{
			activeTileFracGpu = RampMath::Clamp01(in.activeTileFractionOverride);
		}
		else if (numCells > 0)
		{
			const CellMotionField* covMf = (in.prevPeak.motion != nullptr && in.prevPeak.motion->IsWellFormed(out.cellsW, out.cellsH))
				? in.prevPeak.motion
				: ((in.nextPeak.motion != nullptr && in.nextPeak.motion->IsWellFormed(out.cellsW, out.cellsH))
					? in.nextPeak.motion
					: nullptr);
			size_t actC = 0;
			for (int cy = 0; cy < out.cellsH; ++cy)
			{
				const int py0 = cy * cellPx;
				const int py1 = (std::min)(h, py0 + cellPx);
				if (py1 <= effActCovGpu.y0 || py0 >= effActCovGpu.y1) continue;
				for (int cx = 0; cx < out.cellsW; ++cx)
				{
					const int px0 = cx * cellPx;
					const int px1 = (std::min)(w, px0 + cellPx);
					if (px1 <= effActCovGpu.x0 || px0 >= effActCovGpu.x1) continue;
					const size_t ci = static_cast<size_t>(cy) * out.cellsW + cx;
					if (in.faceMask != nullptr && ci < in.faceMask->size() && (*in.faceMask)[ci] != 0u) continue;
					if (covMf != nullptr)
					{
						if (covMf->valid[ci] == 0u || covMf->cls[ci] == RegionMotionClass::Overlay) continue;
						if (cfg_.enableHardFbOcclusionGate && ci < covMf->fbErrorPx.size() &&
						    std::isfinite(covMf->fbErrorPx[ci]) && covMf->fbErrorPx[ci] > kHardFbOcclusionPx)
							continue;
						if (covMf->cls[ci] == RegionMotionClass::Object)
						{
							const double relSpd = std::hypot(covMf->vx[ci] - covMf->camVx[ci], covMf->vy[ci] - covMf->camVy[ci]);
							if (!std::isfinite(relSpd) || (!cfg_.enableEvidenceMotionGate && relSpd >= kFastObjectCutoffPx)) continue;
						}
					}
					++actC;
				}
			}
			activeTileFracGpu = static_cast<double>(actC) / static_cast<double>(numCells);
			if (covMf == nullptr && lastActiveCellFraction_ >= 0.0)
				activeTileFracGpu = (std::min)(activeTileFracGpu, lastActiveCellFraction_);
		}
		bool anyPerRefWarmGpu = false;
		if (cfg_.enableAsymmetricBlindC)
		{
			for (const auto& h : a2eHistoryPerRef_)
				if (h.HasValidHistory()) { anyPerRefWarmGpu = true; break; }
		}
		const bool a2eWarmGpu = a2eHistory_.HasValidHistory() || anyPerRefWarmGpu || gpuEbHistoryWarm_ || in.hasStepPrior;
		const AdaptiveKDecision adaptiveKGpu = ResolveAdaptiveKCap(
			cfg_, w, h, static_cast<int>(in.frameRole), in.isConfirmedPeak, activeTileFracGpu, coverageAdaptiveState_, a2eWarmGpu);
		out.activeTileFraction = adaptiveKGpu.activeTileFraction;
		out.effectiveKCap = adaptiveKGpu.maxExternalRefs;
		out.auto4k60SingleRefActive = adaptiveKGpu.auto4k60Active;
		out.roleAdaptiveKReduced = adaptiveKGpu.roleAdaptiveReduced;
		out.coverageAdaptiveKCapped = adaptiveKGpu.coverageAdaptiveCapped;
		if (standIns != nullptr)
		{
			if (adaptiveKGpu.auto4k60Active)
				standIns->Engage(StandInKind::Auto4k60SingleRefCap, "4K50/60p auto K=1 cap active");
			if (adaptiveKGpu.roleAdaptiveReduced)
				standIns->Engage(StandInKind::RoleAdaptiveKReduced,
					adaptiveKGpu.maxExternalRefs == 0 ? "clean peak K=0 passthrough" : "shallow-dip K=1 cap");
			if (adaptiveKGpu.coverageAdaptiveCapped)
				standIns->Engage(StandInKind::CoverageAdaptiveKCapped, "active-tile coverage hysteresis K=2->1 cap");
		}

		if (!effectiveCut && adaptiveKGpu.maxExternalRefs > 0)
		{
			if (in.prevPeak.cleanTex != nullptr && refCount < adaptiveKGpu.maxExternalRefs)
				tryAddGpuRef(in.prevPeak.cleanTex, false, 0, 0, in.prevPeak.motion, in.prevPeak.isExactCopyOfCurrent, in.prevPeak.ResolvedCameraHomography(), in.prevPeak.focusConfidence, in.prevPeak.cleanSeq, in.prevPeak.frameSpan);
			if (in.nextPeak.cleanTex != nullptr && refCount < adaptiveKGpu.maxExternalRefs)
				tryAddGpuRef(in.nextPeak.cleanTex, false, 1, 1, in.nextPeak.motion, in.nextPeak.isExactCopyOfCurrent, in.nextPeak.ResolvedCameraHomography(), in.nextPeak.focusConfidence, in.nextPeak.cleanSeq, in.nextPeak.frameSpan);
			if (in.prevPeak2.cleanTex != nullptr && refCount < adaptiveKGpu.maxExternalRefs)
			{
				if (hasPrepackedMotion)
				{
					// H5 fixed-slot contract: 3-slot prepacked motionVecTex (0=prev, 1=next, 2=carry) has no slot for prevPeak2.
					++out.motionStandInRefs;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::MotionFieldStandIn, "ProcessFrameGpu 3-slot prepacked motionVecTex has no fixed slot for prevPeak2; prevPeak2 skipped");
				}
				else
				{
					const int p2Slot = pickUnusedSlot(1, 2, 0);
					tryAddGpuRef(in.prevPeak2.cleanTex, false, p2Slot, static_cast<int>(RefRole::PrevPeak2), in.prevPeak2.motion, in.prevPeak2.isExactCopyOfCurrent, in.prevPeak2.ResolvedCameraHomography(), in.prevPeak2.focusConfidence, in.prevPeak2.cleanSeq, in.prevPeak2.frameSpan);
				}
			}
			// UPG-BLKR-3 + UPG-HIGH-1 + RED-BUG-6/7a: Single-resample GPU anchored carry from last confirmed peak
			// using canonical RefRole::PrevPeak2 (2), NEVER self-instrumenting against the same-GOP prevPeak!
			const bool anchorDuplicatesPrevPeak =
				(in.prevPeak.cleanTex != nullptr) &&
				(anchorAgeFrames_ <= 1 || in.prevPeak.cleanTex == anchorCleanTex_ || in.prevPeak.cleanTex == anchorSourceTex_);
			const bool anchorDuplicatesPrevPeak2 =
				(in.prevPeak2.cleanTex != nullptr) &&
				(in.prevPeak2.cleanTex == anchorCleanTex_ || in.prevPeak2.cleanTex == anchorSourceTex_);
			if (!isAuxLumaPass && cfg_.enableAnchoredCarry && hasAnchor_ && !anchorDuplicatesPrevPeak && !anchorDuplicatesPrevPeak2 &&
			    anchorCleanTex_ != nullptr && anchorW_ == w && anchorH_ == h &&
			    anchorAgeFrames_ >= 1 && anchorAgeFrames_ <= maxAnchorAge)
			{
				const int aSlot = hasPrepackedMotion ? 2 : pickUnusedSlot(2, 1, 0);
				const Homography3x3 ancCamH = (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && anchorHomography_.valid)
					? anchorHomography_
					: Homography3x3{};
				const int reqAncSpan = NormalizeFrameSpan(in.anchorFrameSpan);
				const int effAncSpan = reqAncSpan > 1 ? reqAncSpan : (anchorAgeFrames_ > 0 ? anchorAgeFrames_ : 1);
				if (tryAddGpuRef(anchorCleanTex_, false, aSlot, static_cast<int>(RefRole::PrevPeak2), in.hasAnchorComposedMotion ? &in.anchorComposedMotion : nullptr, false, ancCamH, nullptr, kInvalidBandRingSeq, effAncSpan))
				{
					anchoredCarryRefIdx = refCount - 1;
					out.anchoredCarryUsed = true;
					out.carryUsed = true;
					if (ancCamH.valid)
						out.dpbHomographyUsed = true;
					else if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && standIns != nullptr)
						standIns->Engage(StandInKind::AnchorHomographyChainAbsent, "TdV2GpuEngine anchored carry active without valid composed anchorHomography");
				}
			}
			else if (!isAuxLumaPass && cfg_.enableCarryForward && hasCarry_ && carryW_ == w && carryH_ == h)
			{
				const int cSlot = hasPrepackedMotion ? 2 : pickUnusedSlot(2, 1, 0);
				if (tryAddGpuRef(nullptr, true, cSlot, static_cast<int>(RefRole::Carry), in.hasCarryMotion ? &in.carryMotion : nullptr, false, Homography3x3{}, in.carryFocusConfidence, kInvalidBandRingSeq, in.carryFrameSpan))
					out.carryUsed = true;
			}
		}

		out.activeRefCount = static_cast<size_t>(refCount);

		// Shared zero-copy passthrough helper for seed/cut (no refs) and invalid A2 step-prior early closure:
		// copies curClean into carryCleanTex_ + caller output targets and zeroes cell targets cleanly (ZERO ScratchArena).
		// LOW-1: binds ONLY active target descriptors via compile-time guards so Mode::Shadow / partial-output RealTime
		// callers NEVER allocate wasted full-res outYTex_ / outCleanTex_ / outDeltaTex_ dummy textures!
		auto runZeroCopyPassthrough = [&](float mapsLightGain) -> bool
		{
			if (!BandRingActiveForDims(cfg_, in.w, in.h))
				FlushBandRingCache(gpu);
			const bool needCarrySeed = !in.isPulldownRepeat && carryWritesAllowed &&
				(!cfg_.enablePhaseATileEarlyOut || cfg_.enableCarryForward || cfg_.enableAnchoredCarry);
			if (!carryWritesAllowed && !in.isPulldownRepeat)
				++out.noSplitCarrySkips; // P-TD C8: carry not seeded with grain-bearing receivedY
			if (needCarrySeed && !Detail::EnsureTex(gpu, carryCleanTex_, w, h, fmtR32, true, true, true, false))
			{
				ResetCarry(gpu);
				out.carryReset = true;
				return failVisible("TdV2GpuEngine::ProcessFrameGpu carry seed alloc failed", StandInKind::GpuDispatchFailed);
			}
			const bool copyClean = (out.outputCleanTex != nullptr);
			const bool copyOutY = cfg_.ModifiesPixels() && (out.outputYTex != nullptr);
			const bool zeroDelta = (out.tdDeltaTex != nullptr);
			const bool distinctRec = copyOutY && (curCleanTex != in.receivedYTex);

			int seedDispatches = 0;
			if (needCarrySeed || copyClean || copyOutY || zeroDelta)
			{
				const std::string& hdr = getSeedCopyHdr(needCarrySeed, copyClean, copyOutY, zeroDelta, distinctRec);

				pl_shader_desc d[6]{};
				int nDescs = 0;
				d[nDescs++] = VpvGpu::Sampled("src_clean", curCleanTex);
				if (distinctRec)
					d[nDescs++] = VpvGpu::Sampled("src_rec", in.receivedYTex);
				if (needCarrySeed)
					d[nDescs++] = VpvGpu::Storage("dst_carry", carryCleanTex_);
				if (copyClean)
					d[nDescs++] = VpvGpu::Storage("dst_clean", out.outputCleanTex);
				if (copyOutY)
					d[nDescs++] = VpvGpu::Storage("dst_out_y", out.outputYTex);
				if (zeroDelta)
					d[nDescs++] = VpvGpu::Storage("dst_delta", out.tdDeltaTex);

				pl_shader_var sv[3]{};
				int nsv = 0;
				if (seedUseInScale) sv[nsv++] = VpvGpu::Var("u_in_code_scale", &uSeedInScale);
				if (seedUseRecScale && distinctRec) sv[nsv++] = VpvGpu::Var("u_rec_code_scale", &uSeedRecScale);
				if (seedUseOutScale) sv[nsv++] = VpvGpu::Var("u_out_code_scale", &uSeedOutScale);
				if (!VpvGpu::Pass(dispatch, "td_v2_p0_seed_copy", hdr, Shaders::kPassSeedCopy,
				                  d, nDescs, nsv > 0 ? sv : nullptr, nsv, Detail::GroupsFor(w, 16), Detail::GroupsFor(h, 16), 0, 16, 16))
				{
					ResetCarry(gpu);
					out.carryReset = true;
					return failVisible("td_v2_p0_seed_copy dispatch failed", StandInKind::GpuDispatchFailed);
				}
				seedDispatches = 1;
			}

			// Explicitly zero any caller-supplied cell-grid output targets so stale GPU memory never persists.
			const bool zeroMaps = (out.tdMapsTex != nullptr);
			const bool zeroDiag = (out.diagFlagsTex != nullptr);
			const bool zeroGuard = (out.guardCellTex != nullptr);
			const bool zeroWarpDiag = (out.warpDiagTex != nullptr);
			if (zeroMaps || zeroDiag || zeroGuard || zeroWarpDiag)
			{
				pl_tex dstMaps = zeroMaps ? out.tdMapsTex : outTdMapsTex_;
				pl_tex dstDiag = zeroDiag ? out.diagFlagsTex : outDiagFlagsTex_;
				pl_tex dstGuard = zeroGuard ? out.guardCellTex : outGuardCellTex_;
				pl_tex dstWarp = zeroWarpDiag ? out.warpDiagTex : outWarpDiagTex_;
				if (!dstMaps && !Detail::EnsureTex(gpu, outTdMapsTex_, out.cellsW, 3 * out.cellsH, fmtTdMaps, true, true, false, true))
					return failVisible("TdV2GpuEngine::ProcessFrameGpu seed tdMaps target alloc failed", StandInKind::GpuDispatchFailed);
				if (!dstMaps) dstMaps = outTdMapsTex_;
				if (!dstDiag && !Detail::EnsureTex(gpu, outDiagFlagsTex_, out.cellsW, out.cellsH, fmtRGBA32, true, true, false, true))
					return failVisible("TdV2GpuEngine::ProcessFrameGpu seed diag target alloc failed", StandInKind::GpuDispatchFailed);
				if (!dstDiag) dstDiag = outDiagFlagsTex_;
				if (!dstGuard && !Detail::EnsureTex(gpu, outGuardCellTex_, out.cellsW, out.cellsH, fmtRG32, true, true, false, true))
					return failVisible("TdV2GpuEngine::ProcessFrameGpu seed guard target alloc failed", StandInKind::GpuDispatchFailed);
				if (!dstGuard) dstGuard = outGuardCellTex_;
				if (!dstWarp && !Detail::EnsureTex(gpu, outWarpDiagTex_, out.cellsW, out.cellsH, fmtRG32, true, true, false, true))
					return failVisible("TdV2GpuEngine::ProcessFrameGpu seed warpDiag target alloc failed", StandInKind::GpuDispatchFailed);
				if (!dstWarp) dstWarp = outWarpDiagTex_;

				const float uZeroMaps = zeroMaps ? 1.0f : 0.0f;
				const float uZeroDiag = zeroDiag ? 1.0f : 0.0f;
				const float uZeroGuard = zeroGuard ? 1.0f : 0.0f;
				const float uZeroWarp = zeroWarpDiag ? 1.0f : 0.0f;
				const float uMapsLightGain = mapsLightGain;
				pl_shader_desc dz[4] = {
					VpvGpu::Storage("dst_td_maps", dstMaps),
					VpvGpu::Storage("dst_diag", dstDiag),
					VpvGpu::Storage("dst_guard", dstGuard),
					VpvGpu::Storage("dst_warp_diag", dstWarp)
				};
				pl_shader_var vz[5] = {
					VpvGpu::Var("u_zero_maps", &uZeroMaps),
					VpvGpu::Var("u_zero_diag", &uZeroDiag),
					VpvGpu::Var("u_zero_guard", &uZeroGuard),
					VpvGpu::Var("u_zero_warp_diag", &uZeroWarp),
					VpvGpu::Var("u_maps_light_gain", &uMapsLightGain)
				};
				if (!VpvGpu::Pass(dispatch, "td_v2_p0_seed_zero_cells",
				                  getSeedStaticGeom(),
				                  Shaders::kPassSeedZeroCells, dz, 4, vz, 5,
				                  Detail::GroupsFor(out.cellsW, 8), Detail::GroupsFor(out.cellsH, 8), 0, 8, 8))
				{
					ResetCarry(gpu);
					out.carryReset = true;
					return failVisible("td_v2_p0_seed_zero_cells dispatch failed", StandInKind::GpuDispatchFailed);
				}
				++seedDispatches;
			}

			if (out.lumaFocusMapTex != nullptr)
			{
				const float neutralFocus[4] = { 0.0f, 1.0f, 0.0f, 0.0f };
				pl_tex_clear(gpu, out.lumaFocusMapTex, neutralFocus);
			}
			TdMapsView::Block zeroBlock{};
			zeroBlock.f[TdMapsView::kLightGain] = mapsLightGain;
			out.tdMaps.assign(numCells, zeroBlock);
			out.dispatchCount = seedDispatches;
			lastDispatchCount_ = seedDispatches;
			if (needCarrySeed)
			{
				hasCarry_ = true;
				carryW_ = w;
				carryH_ = h;
				carryActive_ = effActive;
				carrySeq_ = in.seq;
			}
						if (!carryWritesAllowed && in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive)
				++out.noSplitCarrySkips; // P-TD C8: anchor/bank not re-seeded without a split
			if (in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive && !in.isPulldownRepeat && carryWritesAllowed)
			{
				if (Detail::EnsureTex(gpu, anchorCleanTex_, w, h, fmtR32, true, true, false, false))
				{
					const std::string& sgAnc = getSeedStaticGeom();
					if (seedHeaderCache_.anchorSeedHdr.empty())
					{
						seedHeaderCache_.anchorSeedHdr = sgAnc +
							(seedUseInScale ? VpvGpu::DefineInt("TD_IN_CODE_SCALE", 1) : std::string()) +
							((seedUseInScale && !seedUseInAffine) ? VpvGpu::DefineInt("TD_IN_CODE_NO_ZERO", 1) : std::string()) +
							Shaders::kCoreHelpers;
					}
					pl_shader_desc da[2] = {
						VpvGpu::Sampled("src_plane", curCleanTex),
						VpvGpu::Storage("dst_plane", anchorCleanTex_)
					};
					pl_shader_var av[1] = { VpvGpu::Var("u_in_code_scale", &uSeedInScale) };
					if (VpvGpu::Pass(dispatch, "td_v2_p0_anchor_seed",
					                 seedHeaderCache_.anchorSeedHdr,
					                 Shaders::kPassCopyPlaneR32, da, 2,
					                 seedUseInScale ? av : nullptr, seedUseInScale ? 1 : 0,
					                 Detail::GroupsFor(w, 16), Detail::GroupsFor(h, 16), 0, 16, 16))
					{
						++seedDispatches;
						out.dispatchCount = seedDispatches;
						lastDispatchCount_ = seedDispatches;
						hasAnchor_ = true;
						anchorW_ = w;
						anchorH_ = h;
						anchorActive_ = effActive;
						anchorAgeFrames_ = 1;
						anchorSeq_ = in.seq;
						anchorHomography_ = AnchorHomographyAtReanchor(in.stepCameraHomography);
						ancBarSlot_ = 0;
						anchorPrecSlot_ = 0;
						anchorSourceTex_ = curCleanTex;
						const bool r32Blittable = ((fmtR32->caps & PL_FMT_CAP_BLITTABLE) != 0);
						if (Detail::EnsureTex(gpu, anchorBarredTex_[0], out.cellsW, out.cellsH, fmtR32, true, true, true, false, r32Blittable))
							Detail::ClearTexZeroR32WithScratch(gpu, anchorBarredTex_[0], out.cellsW, out.cellsH, scratchZeroBuf_);
						if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
						    Detail::EnsureTex(gpu, anchorPrecTex_[0], out.cellsW, out.cellsH, fmtRG32, true, true, true, true))
						{
							const double dS = DepthScale(cfg_.sourceBits);
							const double bqVar = (dS * dS) / 12.0;
							const float pInit = (bqVar > 1e-12) ? static_cast<float>(1.0 / bqVar) : 1.0f;
							scratchFloatBuf_.assign(numCells * 2u, 0.0f);
							for (size_t i = 0; i < numCells; ++i) scratchFloatBuf_[i * 2u] = pInit;
							Detail::UploadFloats(gpu, anchorPrecTex_[0], scratchFloatBuf_.data());
						}
					}
				}
			}
			else if (in.isConfirmedPeak && isFadeActive)
			{
				out.fadeFrozenBank = true;
			}
			else if (hasAnchor_ && !in.isPulldownRepeat && !isAuxLumaPass)
			{
				++anchorAgeFrames_;
			}
			if (!effectiveCut && !isFadeActive && !in.isPulldownRepeat && !isAuxLumaPass &&
			    (in.isConfirmedPeak || in.frameRole == QualityPattern::FrameRole::Peak))
			{
				ebGopEpoch_ = (ebGopEpoch_ + 1u) & 0xFFFFu;
				a2eHistory_.AdvanceGopEpoch();
				for (auto& h : a2eHistoryPerRef_)
					h.AdvanceGopEpoch();
			}
			if (!isAuxLumaPass && !in.isPulldownRepeat)
			{
				hasLastSeq_ = true;
				lastSeq_ = in.seq;
			}
			out.succeeded = true;
			return true;
		};

		// Seed / cut frame with no references: GPU-only copy into carryCleanTex_ + zero targets.
		if (refCount == 0)
		{
			if (in.faceMask != nullptr && !in.faceMask->empty())
			{
				if (in.faceMask->size() != numCells && standIns != nullptr)
				{
					standIns->Engage(
						StandInKind::FaceMaskSizeMismatch,
						in.faceMask->size() < numCells
							? "TdV2GpuEngine::ProcessFrameGpu faceMask undersized vs cell grid; masking trailing cells fail-closed"
							: "TdV2GpuEngine::ProcessFrameGpu faceMask oversized vs cell grid");
				}
				for (size_t i = 0; i < numCells; ++i)
					if (i >= in.faceMask->size() || (*in.faceMask)[i] != 0u) ++out.faceMaskedCells;
			}
			if ((in.faceMaskTex != nullptr || out.faceMaskedCells > 0) && standIns != nullptr)
				standIns->Engage(StandInKind::FaceNonRigidMask);
			return runZeroCopyPassthrough(0.0f);
		}

		// Validate coding step prior upfront (mirrors TdV2ReferenceEngine.h !a2Stats.valid early closure 1:1).
		const Detail::ResolvedA2StepPrior a2 = Detail::ResolveA2StepPrior(
			in.hasStepPrior, in.estimatedStepDelta, in.deadZonePhi, in.zeroCoeffFraction, standIns, cfg_.sourceBits);
		if (!a2.stats.valid)
		{
			if (standIns != nullptr)
			{
				if (a2.inputNonFinite)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine non-finite A2 step/phi stats");
				standIns->Engage(StandInKind::A2StatsInvalid, "invalid stepDelta/deadZonePhi/zeroFrac; delta closed to 0");
			}
			out.a2InvalidCells = numCells;
			if (a2.inputNonFinite)
				out.nonFiniteCells = numCells;
			return runZeroCopyPassthrough(1.0f);
		}

		CoreDispatchParams p{};
		p.seq = in.seq;
		p.w = w;
		p.h = h;
		p.cellsW = out.cellsW;
		p.cellsH = out.cellsH;
		p.cellPx = cellPx;
		p.grainCellPx = cfg_.grainCellPx > 0 ? cfg_.grainCellPx : cellPx;
		p.active = in.activeRect.Empty() ? ActiveRect::Full(w, h) : in.activeRect.ClampedTo(w, h);
		p.recYTex = in.receivedYTex;
		p.curCleanTex = curCleanTex;
		p.hasCleanSplit = hasClean;
		p.inputCodeScale = effInCodeScale;
		p.inputCodeAffine = effInCodeAffine;
		p.receivedInputCodeScale = hasDistinctRecScale ? in.receivedInputCodeScale : 0.0;
		p.outputCodeScale = (std::isfinite(in.outputCodeScale) && in.outputCodeScale > 0.0) ? in.outputCodeScale : 1.0;
		p.auto4k60LmOnlyActive = adaptiveKGpu.auto4k60LmOnlyActive;
		p.motionVecTex = hasPrepackedMotion ? in.motionVecTex : nullptr;
		p.motionMetaTex = hasPrepackedMotion ? in.motionMetaTex : nullptr;
		p.motionMetaFbSlotMask = in.motionMetaFbSlotMask;
		p.cellPriorTex = in.cellPriorTex;
		p.faceMaskTex = in.faceMaskTex;
		p.fastObjectMaskTex = in.fastObjectMaskTex;
		p.codecModelPbTex = in.codecModelPbTex;
		p.curLowBandTex = effCurLowBandTex;
		p.retainedGrainVar = &in.retainedGrainVar;
		p.cellStepScale = &in.cellStepScale;
		p.explicitFocusChangeCells = in.explicitFocusChangeCells;
		p.explicitDefocusedCells = in.explicitDefocusedCells;
		p.faceMask = in.faceMask;
		p.fastObjectMask = in.fastObjectMask;
		p.regionFocusTex = in.regionFocusTex;
		p.regionPriorsTex = in.regionPriorsTex;
		p.edgeMapTex = in.edgeMapTex;
		p.p11FocusConfidence = in.p11FocusConfidence;
		p.p12TextureDensity = in.p12TextureDensity;
		p.edgeMapCells = in.edgeMapCells;
		p.edgeMapPlane = in.edgeMapPlane;
		p.a2 = a2;
		p.hasStepPrior = in.hasStepPrior;
		p.psdShape = in.psdShape;
		p.fadeKeep = effFadeKeep;
		p.transformIdentified8x8 = in.transformIdentified8x8;
		p.frameRole = in.frameRole;
		p.isConfirmedPeak = in.isConfirmedPeak;
		p.isPulldownRepeat = in.isPulldownRepeat;
		p.cacheCurBandsInRing = in.cacheCurBandsInRing;
		p.stepCameraHomography = in.stepCameraHomography;
		p.anchoredCarryRefIdx = anchoredCarryRefIdx;
		p.hasAnchorComposedMotion = in.hasAnchorComposedMotion;
		p.anchorComposedMotion = in.hasAnchorComposedMotion ? &in.anchorComposedMotion : nullptr;
		p.hasDirectPeakToPeakMotion = in.hasDirectPeakToPeakMotion;
		p.directPeakToPeakMotion = in.hasDirectPeakToPeakMotion ? &in.directPeakToPeakMotion : nullptr;
		p.outYTex = out.outputYTex;
		p.outCleanTex = out.outputCleanTex;
		p.outDeltaTex = out.tdDeltaTex;
		p.outTdMapsTex = out.tdMapsTex;
		p.outDiagFlagsTex = out.diagFlagsTex;
		p.outGuardCellTex = out.guardCellTex;
		p.outWarpDiagTex = out.warpDiagTex;
		p.outLumaCellWeightsTex = out.lumaCellWeightsTex;
		p.outLumaCellDiagCTex = out.lumaCellDiagCTex;
		p.outLumaMotionGateTex = out.lumaMotionGateTex;
		p.outLumaFocusMapTex = out.lumaFocusMapTex;
		p.readbackCellDiag = out.readbackCellDiagnostics;

		CoreDispatchOutcome oc{};
		if (!ExecuteGpuCore(gpu, dispatch, p, refSpecs.data(), refCount, arena, oc, standIns))
		{
			out.carryReset = out.carryReset || oc.carryReset;
			out.scratchShort = oc.scratchShort;
			out.lastError = lastError_;
			out.succeeded = false;
			return false;
		}

		out.dispatchCount = oc.dispatches;
		out.guardViolationCells = oc.guardViolationCells;
		out.guardUnreachableCells = oc.guardUnreachableCells;
		out.focusVetoCells = oc.focusVetoCells;
		out.faceMaskedCells = oc.faceMaskedCells;
		out.nonFiniteCells += oc.nonFiniteCells;
		out.singularCells = oc.singularCells;
		out.singleRefA2Cells = oc.singleRefA2Cells;
		out.borderBilinearPixels = oc.borderBilinearPixels;
		out.cellsLimited = oc.cellsLimited;
		out.driftReducedSearchUsed = oc.driftReducedSearchUsed;
		out.usedExternalBandMemo = oc.usedExternalBandMemo;
		out.usedNorm16Bands = oc.usedNorm16Bands;
		out.bandRingHits = oc.bandRingHits;
		out.bandRingMisses = oc.bandRingMisses;
		out.bandRingServedRefs = oc.bandRingServedRefs;
		out.bandRingWarpFallbackRefs = oc.bandRingWarpFallbackRefs;
		out.tdMapsResidualSaturatedCells = oc.tdMapsResidualSaturatedCells;
		out.voterCarryVetoCells = oc.voterCarryVetoCells;
		out.dpbKalmanUpdatedCells = oc.dpbKalmanUpdatedCells;
		out.fadeFrozenBank = out.fadeFrozenBank || oc.fadeFrozenBank;
		out.realTimeLmOnlyActive = oc.realTimeLmOnlyActive;
		out.noSplitCarrySkips += oc.noSplitCarrySkips;
		out.noSplitFineBandUntouched = out.noSplitFineBandUntouched || oc.noSplitFineBandUntouched;
		out.fastObjectMaskedCells = oc.fastObjectMaskedCells;
		out.lumaActiveRefCount = lastLumaActiveRefCount_;
		for (int i = 0; i < 3; ++i)
			out.lumaRefRoles[i] = lastLumaRefRoles_[i];
		if (out.lumaCellWeightsTex == nullptr && outLumaCellWeightsTex_ != nullptr)
			out.lumaCellWeightsTex = outLumaCellWeightsTex_;
		if (out.lumaCellDiagCTex == nullptr && outLumaCellDiagCTex_ != nullptr)
			out.lumaCellDiagCTex = outLumaCellDiagCTex_;
		if (out.lumaMotionGateTex == nullptr && outLumaMotionGateTex_ != nullptr)
			out.lumaMotionGateTex = outLumaMotionGateTex_;
		if (out.lumaFocusMapTex == nullptr && lastLumaFocusMapValid_ && outLumaFocusMapTex_ != nullptr)
			out.lumaFocusMapTex = outLumaFocusMapTex_;
		if (out.readbackCellDiagnostics)
			out.tdMaps = std::move(oc.tdMaps);
		out.succeeded = true;
		return true;
	}

} // namespace Gpu
} // namespace TdV2
