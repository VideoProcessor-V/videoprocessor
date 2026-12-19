// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 GPU Resources — Detail helpers, VRAM estimators, ArenaRequests, BandRing & private scratch lifecycle.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/gpu/TdV2GpuInternal.h>

namespace TdV2
{
namespace Gpu
{
		const LumaStaticPhysics& GetLumaStaticPhysics()
		{
			static const LumaStaticPhysics phys = []() -> LumaStaticPhysics {
				LumaStaticPhysics p{};
				p.gains = ComputeBandWhiteNoiseGains();
				p.gainMD3 = p.gains.mid + p.gains.d3;
				p.fSharp = AnalyticalEdgeFocusRatio(0.0);
				p.fDefocus = AnalyticalEdgeFocusRatio(VpUnit::BandFromBase::kSigmaBase);
				p.fShiftDelta = p.fSharp - p.fDefocus;
				const double s1 = VpUnit::BandFromBase::kSigmaFine;
				const double s2 = VpUnit::BandFromBase::kSigmaBase;
				const double s1Sq = s1 * s1;
				const double s2Sq = s2 * s2;
				const double wStarSq = (2.0 * std::log(s2 / s1)) / (s2Sq - s1Sq);
				p.hmPeakF = std::exp(-(s1Sq * wStarSq) / 2.0) - std::exp(-(s2Sq * wStarSq) / 2.0);
				const double midPassbandPeak = Detail::ComputeMidPassbandPeak(s1Sq, s2Sq, wStarSq);
				p.a2PeakMidSq = midPassbandPeak * midPassbandPeak;
				const double eHRef = 2.0 * std::sqrt(0.5 * s1Sq) - s1;
				const double eMRef = 2.0 * std::sqrt(0.5 * (s1Sq + s2Sq)) - s1 - s2;
				p.naturalHM = (eMRef > kEngineNumFloor) ? (eHRef / eMRef) : 1.0;
				p.pixelBoundSigma = std::sqrt(kHuberKneeSq);
				p.deadZoneStepScale = std::sqrt(3.0) / (1.0 - kDeadZonePhiInter);
				p.rFine = VpUnit::BandFromBase::BandRadius(VpUnit::BandFromBase::kSigmaFine);
				p.rLow = VpUnit::BandFromBase::BandRadius(VpUnit::BandFromBase::kSigmaLow);
				const double hsLow = VpUnit::BandFromBase::HalfSigma(VpUnit::BandFromBase::kSigmaLow);
				p.rHLow = VpUnit::BandFromBase::Radius(hsLow, 3.0, true, 0.0);
				const double sigmaDiff = std::sqrt(
					VpUnit::BandFromBase::kSigmaLow * VpUnit::BandFromBase::kSigmaLow -
					VpUnit::BandFromBase::kSigmaBase * VpUnit::BandFromBase::kSigmaBase);
				p.rFDiff = VpUnit::BandFromBase::BandRadius(sigmaDiff);
				p.rHDiff = VpUnit::BandFromBase::BandRadius(0.5 * sigmaDiff);
				return p;
			}();
			return phys;
		}

	namespace Detail
	{
		bool ClearTexZeroR32WithScratch(pl_gpu gpu, pl_tex tex, int w, int h, std::vector<float>& scratch)
		{
			if (!gpu || !tex || w <= 0 || h <= 0)
				return false;
			if (tex->params.blit_dst)
			{
				const float zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				pl_tex_clear(gpu, tex, zero4);
				return true;
			}
			const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
			if (scratch.size() < n)
				scratch.assign(n, 0.0f);
			pl_tex_transfer_params tp{};
			tp.tex = tex;
			tp.ptr = scratch.data();
			return pl_tex_upload(gpu, &tp);
		}

		bool ClearTexZeroR32(pl_gpu gpu, pl_tex tex, int w, int h)
		{
			if (!gpu || !tex || w <= 0 || h <= 0)
				return false;
			if (tex->params.blit_dst)
			{
				const float zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				pl_tex_clear(gpu, tex, zero4);
				return true;
			}
			std::vector<float> zBuf(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0f);
			pl_tex_transfer_params tp{};
			tp.tex = tex;
			tp.ptr = zBuf.data();
			return pl_tex_upload(gpu, &tp);
		}

		bool UploadFloats(pl_gpu gpu, pl_tex tex, const float* data)
		{
			if (!gpu || !tex || !data)
				return false;
			pl_tex_transfer_params tp{};
			tp.tex = tex;
			tp.ptr = const_cast<float*>(data);
			return pl_tex_upload(gpu, &tp);
		}

		bool DownloadFloats(pl_gpu gpu, pl_tex tex, float* outData)
		{
			if (!gpu || !tex || !outData)
				return false;
			pl_tex_transfer_params tp{};
			tp.tex = tex;
			tp.ptr = outData;
			return pl_tex_download(gpu, &tp);
		}

		float HalfBitsToFloat(uint16_t h)
		{
			const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
			const uint32_t exp = static_cast<uint32_t>(h >> 10) & 0x1Fu;
			const uint32_t mant = static_cast<uint32_t>(h & 0x03FFu);
			uint32_t bits = 0u;
			if (exp == 0u)
			{
				if (mant == 0u)
				{
					bits = sign;
				}
				else
				{
					uint32_t m = mant;
					uint32_t e = 113u; // 127 - 14
					while ((m & 0x0400u) == 0u)
					{
						m <<= 1;
						--e;
					}
					m &= 0x03FFu;
					bits = sign | (e << 23) | (m << 13);
				}
			}
			else if (exp == 0x1Fu)
			{
				bits = sign | 0x7F800000u | (mant << 13);
			}
			else
			{
				bits = sign | ((exp + 112u) << 23) | (mant << 13);
			}
			float f = 0.0f;
			std::memcpy(&f, &bits, sizeof(f));
			return f;
		}

		bool IsTdMapsFormat(pl_tex tex)
		{
			if (tex == nullptr || tex->params.format == nullptr)
				return false;
			const pl_fmt fmt = tex->params.format;
			return fmt->type == PL_FMT_FLOAT &&
			       fmt->num_components == 4 &&
			       fmt->component_depth[0] == 16 &&
			       fmt->component_depth[1] == 16 &&
			       fmt->component_depth[2] == 16 &&
			       fmt->component_depth[3] == 16;
		}

		bool DownloadTdMapsFloats(pl_gpu gpu, pl_tex tex, float* outData)
		{
			if (!gpu || !tex || !outData || tex->params.format == nullptr)
				return false;
			if (IsTdMapsFormat(tex))
			{
				const size_t count = static_cast<size_t>(tex->params.w) * static_cast<size_t>(tex->params.h) * 4u;
				std::vector<uint16_t> hb(count, 0u);
				pl_tex_transfer_params tp{};
				tp.tex = tex;
				tp.ptr = hb.data();
				if (!pl_tex_download(gpu, &tp))
					return false;
				for (size_t i = 0; i < count; ++i)
					outData[i] = HalfBitsToFloat(hb[i]);
				return true;
			}
			const pl_fmt fmt = tex->params.format;
			if (fmt->type == PL_FMT_FLOAT && fmt->num_components == 4 && fmt->component_depth[0] == 32)
				return DownloadFloats(gpu, tex, outData);
			return false;
		}

		void AppendTdVramShedLevels(
			VpSkeleton::VramUser& u, uint64_t lumaBytes, uint64_t chromaBytes, uint64_t lateCarryBytes)
		{
			const uint64_t fullBytes = lumaBytes + chromaBytes + lateCarryBytes;
			u.levels.push_back(fullBytes);
			u.levelText.push_back(nullptr);
			if (lateCarryBytes > 0)
			{
				u.levels.push_back(lumaBytes + chromaBytes);
				u.levelText.push_back("no late carry (GPU memory shed)");
			}
			if (chromaBytes > 0 && lumaBytes > 0)
			{
				u.levels.push_back(lumaBytes);
				u.levelText.push_back("luma only (GPU chroma shed)");
			}
			if (!u.levels.empty() && u.levels.back() > 0)
			{
				u.levels.push_back(0);
				u.levelText.push_back("off (GPU memory shed)");
			}
		}

		bool UploadPlaneR32F(pl_gpu gpu, pl_tex tex, const TdV2Plane& plane)
		{
			if (plane.Empty())
				return false;
			std::vector<float> buf(plane.v.size());
			for (size_t i = 0; i < plane.v.size(); ++i)
				buf[i] = static_cast<float>(plane.v[i]);
			return UploadFloats(gpu, tex, buf.data());
		}

		bool DownloadPlaneR32F(pl_gpu gpu, pl_tex tex, int w, int h, TdV2Plane& outPlane)
		{
			if (w <= 0 || h <= 0)
				return false;
			std::vector<float> buf(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0f);
			if (!DownloadFloats(gpu, tex, buf.data()))
				return false;
			outPlane = TdV2Plane(w, h, 0.0);
			for (size_t i = 0; i < buf.size(); ++i)
				outPlane.v[i] = static_cast<double>(buf[i]);
			return true;
		}

		bool DownloadDeltaRG32F(pl_gpu gpu, pl_tex tex, int w, int h, TdV2Plane& outDelta, bool& outAnyBoundEngaged)
		{
			outAnyBoundEngaged = false;
			if (w <= 0 || h <= 0)
				return false;
			const size_t pxCount = static_cast<size_t>(w) * static_cast<size_t>(h);
			std::vector<float> buf(pxCount * 2u, 0.0f);
			if (!DownloadFloats(gpu, tex, buf.data()))
				return false;
			outDelta = TdV2Plane(w, h, 0.0);
			for (size_t i = 0; i < pxCount; ++i)
			{
				outDelta.v[i] = static_cast<double>(buf[i * 2u + 0u]);
				const float flRaw = buf[i * 2u + 1u];
				if (std::isfinite(flRaw) && flRaw > 0.5f &&
				    (static_cast<unsigned>(std::llround(static_cast<double>(flRaw))) & 1u) != 0u)
				{
					outAnyBoundEngaged = true;
				}
			}
			return true;
		}

		std::string StaticGeomDefines(int w, int h, int cw, int ch, int cellPx)
		{
			std::string s;
			s += VpvGpu::DefineInt("TD_W", w);
			s += VpvGpu::DefineInt("TD_H", h);
			s += VpvGpu::DefineInt("TD_HALF_W", (w + 1) / 2);
			s += VpvGpu::DefineInt("TD_HALF_H", (h + 1) / 2);
			s += VpvGpu::DefineInt("TD_CW", cw);
			s += VpvGpu::DefineInt("TD_CH", ch);
			s += VpvGpu::DefineInt("TD_CELL_PX", cellPx);
			s += VpvGpu::DefineInt("TD_RING_SLOT_MAX", TdV2GpuEngine::kBandRingSlots - 1);
			s += VpvGpu::Define("TD_NUM_FLOOR", kEngineNumFloor);
			s += VpvGpu::Define("TD_HOMOGRAPHY_W_FLOOR", kHomographyDenominatorFloor);
			return s;
		}

		ResolvedA2StepPrior ResolveA2StepPrior(
			bool hasStepPrior, double estimatedStepDelta, double deadZonePhi, double zeroCoeffFraction,
			StandInRegistry* standIns, int sourceBits)
		{
			ResolvedA2StepPrior r{};
			r.effStepDelta = estimatedStepDelta;
			r.effPhi = deadZonePhi;
			r.effZeroFrac = zeroCoeffFraction;
			r.inputNonFinite = !std::isfinite(r.effPhi) || !std::isfinite(r.effZeroFrac);
			if (!hasStepPrior)
			{
				if (!r.inputNonFinite)
				{
					r.effStepDelta = kDefaultStepPriorLsb * DepthScale(sourceBits); // True 1-LSB quantization step scaled for sourceBits
					r.effPhi = kUniformRoundingPhi;        // Unbiased uniform output rounding (phi = 0.5 -> V1 = 1/12)
					r.effZeroFrac = 0.0;                   // Uniform rounding cell without invented pi0
					if (standIns != nullptr)
						standIns->Engage(StandInKind::StepPriorDefault);
				}
				else
				{
					r.effStepDelta = -1.0;
				}
			}
			else
			{
				if (!std::isfinite(r.effStepDelta))
					r.inputNonFinite = true;
				if (r.inputNonFinite || r.effStepDelta <= 0.0 || r.effPhi <= 0.0 || r.effPhi >= 1.0 ||
				    r.effZeroFrac < 0.0 || r.effZeroFrac > 1.0)
				{
					r.effStepDelta = -1.0;
				}
			}
			r.stats = ComputeRoundingCellStats(r.effStepDelta, r.effPhi, r.effZeroFrac);
			return r;
		}

		std::vector<VpSkeleton::ArenaRequest> BuildArenaRequests(
			int w, int h, int cellPx, Preset preset,
			bool useNorm16Bands, bool needAnchorWarpedVal)
		{
			std::vector<VpSkeleton::ArenaRequest> reqs;
			if (w <= 0 || h <= 0)
				return reqs;

			const bool compact = (preset == Preset::RealTime);
			const bool norm16 = compact && useNorm16Bands;
			const int effCellPx = cellPx > 0 ? cellPx : kCanonicalBlockPx;
			const uint32_t uw = static_cast<uint32_t>(w);
			const uint32_t uh = static_cast<uint32_t>(h);
			const uint32_t wHalf = static_cast<uint32_t>((w + 1) / 2);
			const uint32_t hHalf = static_cast<uint32_t>((h + 1) / 2);
			const uint32_t cw = static_cast<uint32_t>((w + effCellPx - 1) / effCellPx);
			const uint32_t ch = static_cast<uint32_t>((h + effCellPx - 1) / effCellPx);

			auto pushReq = [&](uint32_t rw, uint32_t rh, VpSkeleton::TexFormat fmt, uint8_t count)
			{
				VpSkeleton::ArenaRequest r;
				r.scope = kArenaScope;
				r.owner = kArenaOwner;
				r.tier = VpSkeleton::Tier::T1;
				r.shape = VpSkeleton::TexShape{ rw, rh, fmt };
				r.count = count;
				reqs.push_back(r);
			};

			if (compact)
			{
				if (norm16)
				{
					// SC-06 + Phase 2A (Stage-2 V-10): RG16 band storage + 2 x R32F (FTZ-safe packed 2-LSB deltaScratch + fineDiffScratch)
					// replacing RG32F x 2 (126.56 -> 63.28 MiB = exact -63.28 MiB arena reduction at 4K!).
					pushReq(uw, uh, VpSkeleton::TexFormat::RG16, 4);         // curBandsMH, refBandsMH[0..2]
					pushReq(wHalf, hHalf, VpSkeleton::TexFormat::RG16, 5);   // curBandsLD3, refBandsLD3[0..2], bandHalfTmp
					pushReq(uw, uh, VpSkeleton::TexFormat::R32F, 2);         // deltaScratch (FTZ-safe 2-LSB R32F) + fineDiffScratch (R32F)
				}
				else
				{
					pushReq(uw, uh, VpSkeleton::TexFormat::RG32F, 5);        // curBandsMH, refBandsMH[0..2], deltaScratch (strictly FP32 per plan L60)
					pushReq(wHalf, hHalf, VpSkeleton::TexFormat::RG32F, 5);  // curBandsLD3, refBandsLD3[0..2], bandHalfTmp (FP32)
				}
			}
			else
			{
				pushReq(uw, uh, VpSkeleton::TexFormat::RGBA32F, 5);      // curBands, refBands[0..2], bandTmpH
				pushReq(uw, uh, VpSkeleton::TexFormat::RG32F, 1);        // deltaScratch
			}
			if (compact)
			{
				// Phase 2B (F5): Compact RealTime fuses p1_warp + p1_cur_fine_down into p1_warp_fine_down,
				// eliminating the warpedVal arena scratch plane (-15.82 MiB norm16 / -31.64 MiB FP32 at 4K!),
				// except when DPB Kalman anchored-carry needs the warped anchor plane (PROD-22).
				if (needAnchorWarpedVal)
					pushReq(uw, uh, norm16 ? VpSkeleton::TexFormat::R16 : VpSkeleton::TexFormat::R32F, 1); // warpedVal for Kalman anchor
				pushReq(uw, uh, VpSkeleton::TexFormat::R16, 2);          // refFlags[0..1] (ping-pong packed 3-ref x 3-bit)
			}
			else
			{
				pushReq(uw, uh, VpSkeleton::TexFormat::R32F, 1);         // warpedVal (reused across k=K-1..0)
				pushReq(uw, uh, VpSkeleton::TexFormat::R16, 2);          // refFlags[0..1] (ping-pong packed 3-ref x 3-bit)
			}
			pushReq(3u * cw, ch, VpSkeleton::TexFormat::RGBA32F, 3);     // motionGate, cellWeights, cellDiagC
			pushReq(3u * cw, 3u * ch, VpSkeleton::TexFormat::RGBA32F, 1);// cellStats (Chan-Pebay 10 floats/band/cell)
			pushReq(cw, ch, VpSkeleton::TexFormat::RGBA32F, 1);          // cellFocus (focusFlags[bit0..5], cellOwnGrainVar, spatialRms, isFace)
			return reqs;
		}

	} // namespace Detail

	void TdV2GpuEngine::SetConfig(const Config& cfg)
	{
		if (!cfg.IsEnabled() && hasCarry_)
			ResetCarry();
		if ((cfg_.enableAnchoredCarry && !cfg.enableAnchoredCarry) ||
		    (cfg_.enableDpbDetailBankV2 && !cfg.enableDpbDetailBankV2))
		{
			hasAnchor_ = false;
			anchorW_ = 0;
			anchorH_ = 0;
			anchorActive_ = ActiveRect{};
			anchorAgeFrames_ = 0;
			anchorSeq_ = kInvalidBandRingSeq;
			ancBarSlot_ = 0;
			anchorSourceTex_ = nullptr;
			anchorHomography_ = Homography3x3{};
			anchorPrecSlot_ = 0;
			hasAnchorSampleSig_ = false;
			anchorSampleSig_.clear();
			anchorSampleW_ = 0;
			anchorSampleH_ = 0;
		}
		if (cfg_.enableTwoFrameSameRoleStatsPool && !cfg.enableTwoFrameSameRoleStatsPool)
		{
			for (int r = 0; r < 3; ++r)
			{
				hasPrevRoleStats_[r] = false;
				prevRoleStatsCw_[r] = 0;
				prevRoleStatsCh_[r] = 0;
				prevRoleStatsK_[r] = 0;
				prevRoleStatsTimeSec_[r] = 0.0;
				for (int j = 0; j < 3; ++j)
					prevRoleStatsRoles_[r][j] = 0;
			}
		}
		if (ClampHBandTopSigma(cfg.hBandTopSigma) != ClampHBandTopSigma(cfg_.hBandTopSigma))
		{
			for (BandRingSlot& s : bandRing_)
			{
				s.valid = false;
				s.srcTex = nullptr;
				s.seq = 0;
				s.topSigma = 0.0;
			}
			hasAnchor_ = false;
			anchorW_ = 0;
			anchorH_ = 0;
			anchorActive_ = ActiveRect{};
			anchorAgeFrames_ = 0;
			anchorSeq_ = kInvalidBandRingSeq;
			ancBarSlot_ = 0;
			anchorSourceTex_ = nullptr;
			anchorHomography_ = Homography3x3{};
			anchorPrecSlot_ = 0;
			hasAnchorSampleSig_ = false;
			anchorSampleSig_.clear();
			anchorSampleW_ = 0;
			anchorSampleH_ = 0;
			ebHistResetPending_ = true;
			gpuEbHistoryWarm_ = false;
			ebPriorIsZeroed_ = false;
			for (bool& b : hasPrevRoleStats_)
				b = false;
			coreHeaderCache_.Clear();
			qualityEvHeaderCache_.Clear();
		}
		cfg_ = cfg;
	}

	void TdV2GpuEngine::ResetCarry(pl_gpu gpu)
	{
		if (gpu != nullptr && ownerGpu_ != nullptr && ownerGpu_ != gpu)
		{
			// SCO-S-3: handles belong to another pl_gpu that may already be destroyed; forget without dereferencing it.
			Release(nullptr);
			return;
		}
		hasCarry_ = false;
		carryW_ = 0;
		carryH_ = 0;
		carryActive_ = ActiveRect{};
		carrySeq_ = kInvalidBandRingSeq;
		hasAnchor_ = false;
		anchorW_ = 0;
		anchorH_ = 0;
		anchorActive_ = ActiveRect{};
		anchorAgeFrames_ = 0;
		anchorSeq_ = kInvalidBandRingSeq;
		ancBarSlot_ = 0;
		anchorSourceTex_ = nullptr;
		anchorHomography_ = Homography3x3{};
		anchorPrecSlot_ = 0;
		hasAnchorSampleSig_ = false;
		anchorSampleSig_.clear();
		anchorSampleW_ = 0;
		anchorSampleH_ = 0;
		lastProcessedW_ = 0;
		lastProcessedH_ = 0;
		lastProcessedActive_ = ActiveRect{};
		hasLastSeq_ = false;
		lastSeq_ = 0;
		elapsedSec_ = 0.0;
		a2eHistory_.Reset();
		for (auto& hRef : a2eHistoryPerRef_)
			hRef.Reset();
		gpuEbHistoryWarm_ = false;
		ebHistSlot_ = 0;
		ebHistWriteIdx_ = 0;
		ebGopEpoch_ = 0;
		ebHistResetPending_ = true;
		ebPriorIsZeroed_ = false;
		csumSlot_ = 0;
		csumPrevReady_ = false;
		lastActiveCellFraction_ = -1.0;
		lastLumaActiveRefCount_ = 0;
		lastLumaRefRoles_[0] = -1;
		lastLumaRefRoles_[1] = -1;
		lastLumaRefRoles_[2] = -1;
		lastLumaFocusMapValid_ = false;
		coverageAdaptiveState_.Reset();
		const bool canDestroy = (gpu != nullptr) && (ownerGpu_ == nullptr || ownerGpu_ == gpu);
		FlushBandRingCache(canDestroy ? gpu : nullptr);
		for (int r = 0; r < 3; ++r)
		{
			hasPrevRoleStats_[r] = false;
			prevRoleStatsCw_[r] = 0;
			prevRoleStatsCh_[r] = 0;
			prevRoleStatsK_[r] = 0;
			prevRoleStatsTimeSec_[r] = 0.0;
			for (int j = 0; j < 3; ++j)
				prevRoleStatsRoles_[r][j] = 0;
			if (canDestroy && prevRoleStatsTex_[r] != nullptr)
				pl_tex_destroy(gpu, &prevRoleStatsTex_[r]);
			if (canDestroy && prevRoleRefEnergyTex_[r] != nullptr)
				pl_tex_destroy(gpu, &prevRoleRefEnergyTex_[r]);
		}
		if (canDestroy)
		{
			for (pl_tex* t : { &carryCleanTex_, &anchorCleanTex_, &anchorBarredTex_[0], &anchorBarredTex_[1], &anchorPrecTex_[0], &anchorPrecTex_[1], &cellDriftTex_, &ebHistTex_[0], &ebHistTex_[1] })
			{
				if (*t != nullptr)
					pl_tex_destroy(gpu, t);
			}
		}
	}

	void TdV2GpuEngine::Release(pl_gpu gpu)
	{
		const bool sameGpu = (gpu != nullptr) && (ownerGpu_ == nullptr || ownerGpu_ == gpu);
		ResetCarry(sameGpu ? gpu : nullptr);
		if (sameGpu)
		{
			DestroyPrivateScratch(gpu);
			for (pl_tex* t : {
				&inRecYTex_, &inCleanYTex_, &inRefCleanTex_, &inCodecModelPbTex_,
				&inMotionVecTex_, &inMotionMetaTex_, &inCellPriorTex_, &inFaceMaskTex_, &inFastObjectMaskTex_,
				&inAnchorCompMvTex_, &inDirectP2pMvTex_,
				&inRegionFocusTex_, &inRegionPriorsTex_, &inEdgeMapTex_, &cellRegionAuxTex_, &cellRefBandEnergyTex_, &bandRingFiniteTex_,
				&outYTex_, &outCleanTex_, &outDeltaTex_, &outTdMapsTex_,
				&outDiagFlagsTex_, &outGuardCellTex_, &guardDilTex_, &outWarpDiagTex_, &outLumaCellWeightsTex_,
				&outLumaCellDiagCTex_, &outLumaMotionGateTex_, &outLumaFocusMapTex_,
				&ebPriorTex_, &ebPriorRawTex_, &ebScratchTex_, &ebHistTex_[0], &ebHistTex_[1], &counterSummaryTex_[0], &counterSummaryTex_[1], &prevRoleStatsTex_[0], &prevRoleStatsTex_[1], &prevRoleStatsTex_[2], &prevRoleRefEnergyTex_[0], &prevRoleRefEnergyTex_[1], &prevRoleRefEnergyTex_[2],
				&dummySampledTex_[0], &dummySampledTex_[1], &dummySampledTex_[2], &dummySampledTex_[3],
				&anchorCleanTex_, &anchorBarredTex_[0], &anchorBarredTex_[1], &anchorPrecTex_[0], &anchorPrecTex_[1], &cellDriftTex_,
				&chromaCodedDeltaTex_, &chromaDelivUvTex_, &chromaDelivRgbTex_,
				&chromaOutUvTex_, &chromaOutRgbTex_, &chromaOutDeltaTex_ })
			{
				if (*t != nullptr)
					pl_tex_destroy(gpu, t);
			}
			paramSsboPool_.Destroy(gpu);
		}
		else
		{
			for (pl_tex* t : {
				&privCurBands_, &privRefBands_[0], &privRefBands_[1], &privRefBands_[2], &privBandTmpH_,
				&privCurBandsMH_, &privRefBandsMH_[0], &privRefBandsMH_[1], &privRefBandsMH_[2],
				&privCurBandsLD3_, &privRefBandsLD3_[0], &privRefBandsLD3_[1], &privRefBandsLD3_[2], &privBandHalfTmp_,
				&privWarpedVal_, &privRefFlags_[0], &privRefFlags_[1],
				&privDeltaScratch_, &privFineDiffScratch_, &privDeltaPocsScratch_,
				&privMotionGate_, &privCellWeights_, &privCellDiagC_, &privCellStats_, &privCellFocus_,
				&ebPriorTex_, &ebPriorRawTex_, &ebScratchTex_, &ebHistTex_[0], &ebHistTex_[1], &counterSummaryTex_[0], &counterSummaryTex_[1], &prevRoleStatsTex_[0], &prevRoleStatsTex_[1], &prevRoleStatsTex_[2], &prevRoleRefEnergyTex_[0], &prevRoleRefEnergyTex_[1], &prevRoleRefEnergyTex_[2],
				&dummySampledTex_[0], &dummySampledTex_[1], &dummySampledTex_[2], &dummySampledTex_[3],
				&carryCleanTex_, &anchorCleanTex_, &anchorBarredTex_[0], &anchorBarredTex_[1], &anchorPrecTex_[0], &anchorPrecTex_[1], &cellDriftTex_,
				&inRecYTex_, &inCleanYTex_, &inRefCleanTex_, &inCodecModelPbTex_,
				&inMotionVecTex_, &inMotionMetaTex_, &inCellPriorTex_, &inFaceMaskTex_, &inFastObjectMaskTex_,
				&inAnchorCompMvTex_, &inDirectP2pMvTex_,
				&inRegionFocusTex_, &inRegionPriorsTex_, &inEdgeMapTex_, &cellRegionAuxTex_, &cellRefBandEnergyTex_, &bandRingFiniteTex_,
				&outYTex_, &outCleanTex_, &outDeltaTex_, &outTdMapsTex_,
				&outDiagFlagsTex_, &outGuardCellTex_, &guardDilTex_, &outWarpDiagTex_, &outLumaCellWeightsTex_,
				&outLumaCellDiagCTex_, &outLumaMotionGateTex_, &outLumaFocusMapTex_,
				&chromaCodedDeltaTex_, &chromaDelivUvTex_, &chromaDelivRgbTex_,
				&chromaOutUvTex_, &chromaOutRgbTex_, &chromaOutDeltaTex_ })
			{
				*t = nullptr;
			}
			for (BandRingSlot& s : bandRing_)
			{
				s.fullTex = nullptr;
				s.mhTex = nullptr;
				s.ld3Tex = nullptr;
			}
			paramSsboPool_.Forget();
		}
		ownerGpu_ = nullptr;
		lastLumaActiveRefCount_ = 0;
		lastLumaRefRoles_[0] = -1;
		lastLumaRefRoles_[1] = -1;
		lastLumaRefRoles_[2] = -1;
		lastLumaFocusMapValid_ = false;
		renderKeyArmed_ = false;
		armedRenderKey_ = UINT64_MAX;
		seedHeaderCache_.Clear();
		chromaApplyHeaderCache_.Clear();
		qualityEvHeaderCache_.Clear();
		coreHeaderCache_.Clear();
		ebPriorIsZeroed_ = false;
		std::vector<float>().swap(scratchZeroBuf_);
		std::vector<float>().swap(scratchMotVecBuf_);
		std::vector<float>().swap(scratchMotMetaBuf_);
		std::vector<float>().swap(scratchFloatBuf_);
		std::vector<float>().swap(scratchMapsBuf_);
		std::vector<float>().swap(scratchDiagBuf_);
		std::vector<float>().swap(scratchGuardBuf_);
		std::vector<float>().swap(scratchWarpDiagBuf_);
	}

	std::vector<VpSkeleton::ArenaRequest> TdV2GpuEngine::ArenaRequests(
		pl_gpu gpu, int w, int h, int cellPx, Preset preset,
		bool useNorm16Bands, bool needAnchorWarpedVal)
	{
		if (!gpu || w <= 0 || h <= 0)
			return {};
		if (!VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F))
		{
			return {};
		}
		const bool effNorm16 = (preset == Preset::RealTime) && useNorm16Bands &&
		                       (VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16) != nullptr);
		return Detail::BuildArenaRequests(w, h, cellPx, preset, effNorm16, needAnchorWarpedVal);
	}

	std::vector<VpSkeleton::ArenaRequest> TdV2GpuEngine::ArenaRequestsForConfig(
		pl_gpu gpu, int w, int h, const Config& cfg)
	{
		const bool needAnchorWarpedVal = cfg.enableDpbDetailBankV2 && cfg.enableAnchoredCarry && cfg.enableDpbKalmanAccum;
		return ArenaRequests(gpu, w, h, cfg.cellPx, Detail::BandStoragePreset(cfg), ShouldUseNorm16Bands(cfg), needAnchorWarpedVal);
	}

	uint64_t TdV2GpuEngine::EstimatedScratchVramBytes(
		int w, int h, int cellPx, Preset preset,
		bool useNorm16Bands, bool needAnchorWarpedVal)
	{
		uint64_t total = 0;
		for (const VpSkeleton::ArenaRequest& r : Detail::BuildArenaRequests(w, h, cellPx, preset, useNorm16Bands, needAnchorWarpedVal))
			total += VpSkeleton::ShapeBytes(r.shape) * static_cast<uint64_t>(r.count);
		// Phase 2A (V-10): Both FTZ-safe 2-LSB R32F deltaScratch and R32F fineDiffScratch are directly inside
		// BuildArenaRequests (63.28 MiB combined vs 126.56 MiB RG32F x 2 => exact -63.28 MiB scratch reduction!).
		return total;
	}

	uint64_t TdV2GpuEngine::EstimatedScratchVramBytesForConfig(int w, int h, const Config& cfg)
	{
		const bool needAnchorWarpedVal = cfg.enableDpbDetailBankV2 && cfg.enableAnchoredCarry && cfg.enableDpbKalmanAccum;
		return EstimatedScratchVramBytes(w, h, cfg.cellPx, Detail::BandStoragePreset(cfg), ShouldUseNorm16Bands(cfg), needAnchorWarpedVal);
	}

	uint64_t TdV2GpuEngine::EstimatedChromaVramBytes(int w, int h)
	{
		if (w <= 0 || h <= 0)
			return 0;
		const uint64_t px = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
		const uint64_t bRG32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RG32F);
		const uint64_t bRGBA32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RGBA32F);
		return 3u * px * bRG32 + 3u * px * bRGBA32;
	}

	uint64_t TdV2GpuEngine::EstimatedChromaVramBytesFor(
		int lumaW, int lumaH, DeliveredChromaFormat deliv, ChromaSubsampling coded)
	{
		if (lumaW <= 0 || lumaH <= 0)
			return 0;
		const int dSubX = DeliveredSubsampleX(deliv);
		const int dSubY = DeliveredSubsampleY(deliv);
		const int cSubX = SubsampleX(coded);
		const int cSubY = SubsampleY(coded);
		const uint64_t dPx = static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaW, dSubX)) *
		                     static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaH, dSubY));
		const uint64_t cPx = static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaW, cSubX)) *
		                     static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaH, cSubY));
		const uint64_t bRG32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RG32F);
		const uint64_t bRGBA32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RGBA32F);
		// Common coded delta (cW x cH RG32F) + delivered output delta (dW x dH RG32F):
		uint64_t total = cPx * bRG32 + dPx * bRG32;
		if (deliv == DeliveredChromaFormat::Rgb444)
		{
			// Active RGB path: chromaDelivRgbTex_ + chromaOutRgbTex_ (2 x dW x dH RGBA32F).
			total += 2u * dPx * bRGBA32;
		}
		else
		{
			// Active YUV path: chromaDelivUvTex_ (dW x dH RG32F) + chromaOutUvTex_ (dW x dH RGBA32F).
			total += dPx * (bRG32 + bRGBA32);
		}
		return total;
	}

	uint64_t TdV2GpuEngine::EstimatedPersistentVramBytes(
		int w, int h, int cellPx, Preset preset,
		bool includeChroma, bool includeRealTimeInternalOutputs,
		bool includeCpuStagingInputs,
		bool includeTwoFrameStatsPool,
		bool includeAnchoredCarry,
		bool includeLumaWeightsExport,
		bool includeRegionStagingInputs,
		bool includeBandRing,
		bool useNorm16Bands,
		bool includeFastObjectMask,
		bool includeAsymmetricBlindC,
		bool includeFocusMapBokehGate)
	{
		if (w <= 0 || h <= 0)
			return 0;
		const int effCellPx = cellPx > 0 ? cellPx : kCanonicalBlockPx;
		const uint64_t px = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
		const uint64_t halfPx = static_cast<uint64_t>((w + 1) / 2) * static_cast<uint64_t>((h + 1) / 2);
		const uint64_t cw = static_cast<uint64_t>((w + effCellPx - 1) / effCellPx);
		const uint64_t ch = static_cast<uint64_t>((h + effCellPx - 1) / effCellPx);
		const uint64_t cells = cw * ch;

		const uint64_t bR32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::R32F);
		const uint64_t bRG16 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RG16);
		const uint64_t bRG32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RG32F);
		const uint64_t bRGBA32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RGBA32F);
		const uint64_t bTdMaps = VpSkeleton::BytesPerTexel(kTdMapsTexFormat);

		const bool compact = (preset == Preset::RealTime);
		uint64_t total = 0;
		// Persistent carryCleanTex_ (1 x R32F)
		total += 1u * px * bR32;
		// Core persistent cell-grid IO/output textures + compact EB prior (3x2) & live counter summary (2x1) (UPG-MED-3):
		total += (3u * cells) * (2u * bRGBA32); // inMotionVecTex_, inMotionMetaTex_
		total += (3u * cells) * bTdMaps;        // outTdMapsTex_ (C21: kTdMapsTexFormat RGBA16F)
		total += 2u * cells * bRGBA32;          // outDiagFlagsTex_, inCellPriorTex_
		total += 2u * cells * bRG32;            // outGuardCellTex_, outWarpDiagTex_
		total += 1u * cells * bR32;             // inFaceMaskTex_
		total += 1u * cells * bR32;             // guardDilTex_ (P-TD C7 dilated guard fractions)
		if (includeFastObjectMask)
			total += 1u * cells * bR32;         // inFastObjectMaskTex_ (B3: lazily allocated only when fastObjectMask non-zero!)
		total += 4u * cells * bRGBA32;          // cellRefBandEnergyTex_ (2*cw x 2*ch RGBA32F: row 0 = spatial, row 1 = allValid for PROD-07)
		total += static_cast<uint64_t>(kBandRingSlots) * bR32; // bandRingFiniteTex_ (4x1 R32F = 16 B, DelayBudget::kDesignDepth)
		const uint64_t ebRefMul = includeAsymmetricBlindC ? static_cast<uint64_t>(kMaxGpuEbRoles) : 1u;
		total += (6u * ebRefMul) * bRGBA32;                  // ebPriorTex_ (3x2 or 12x2 RGBA32F)
		total += (3u * ebRefMul * cells) * bRGBA32;          // ebScratchTex_ (3*cw x ch or 3*cw x 4*ch RGBA32F)
		total += 4u * bRGBA32;                               // dummySampledTex_[0..3] (4 x 1x1 RGBA32F = 64 B, RED-BUG-3 + A4-1)
		if (compact)
		{
			total += 6u * bRGBA32;                           // counterSummaryTex_[0..1] (2 x 3x1 RGBA32F = 96 B)
			total += (6u * ebRefMul) * bRGBA32;              // ebPriorRawTex_ (3x2 or 12x2 RGBA32F GPU EB history staging)
			total += 2u * 32u * (6u * ebRefMul) * bRGBA32;   // ebHistTex_[0..1] (2 x 32x6 or 2 x 32x24 RGBA32F GPU rolling-median ring)
		}
		if (includeLumaWeightsExport)
			total += (9u * cells) * bRGBA32;    // M3: outLumaCellWeightsTex_ + outLumaCellDiagCTex_ + outLumaMotionGateTex_
		if (includeAnchoredCarry)
			total += 1u * px * bR32 + 2u * cells * bR32 + 3u * cells * bRG32 + 2u * cells * bRGBA32; // M3: anchorClean_, anchorBarred_[2], cellDrift_, anchorPrec_[2], anchor/direct MV
		if (includeTwoFrameStatsPool)
			total += (3u * (9u + 3u) * cells) * bRGBA32; // prevRoleStatsTex_[0..2] + prevRoleRefEnergyTex_[0..2] (3*cw x ch incl. saved grain)
		if (includeRegionStagingInputs)
			total += (4u * cells) * bRGBA32 + 1u * px * bR32; // inRegionFocusTex_, inRegionPriorsTex_, cellRegionAuxTex_ (2*cw*ch), inEdgeMapTex_ (M3)
		if (includeFocusMapBokehGate)
		{
			total += 1u * cells * bRGBA32; // outLumaFocusMapTex_ (cw x ch RGBA32F)
			if (!includeRegionStagingInputs)
				total += 1u * cells * bRGBA32; // inRegionFocusTex_ when p11FocusConfidence uploaded without A4-1
		}
		if (includeBandRing)
		{
			// B2/M3 + Stage 4: Explicit VRAM budget for DelayBudget::kDesignDepth (4-slot) decoded-frame band ring cache.
			const uint64_t nSlots = static_cast<uint64_t>(kBandRingSlots);
			const uint64_t bBandRG = useNorm16Bands ? bRG16 : bRG32;
			total += compact ? (nSlots * (px + halfPx) * bBandRG) : (nSlots * px * bRGBA32);
		}
		// Reference preset (or CPU-staging ProcessFrame under RealTime) budgets all 6 full-res R32F staging/output
		// textures (inRecYTex_, inCleanYTex_, inRefCleanTex_, inCodecModelPbTex_, outYTex_, outCleanTex_) +
		// 1 full-res RG32F (outDeltaTex_). Zero-copy RealTime ProcessFrameGpu uses caller-supplied outputs unless
		// includeRealTimeInternalOutputs is true (budgets engine-owned fallback outYTex_, outCleanTex_, outDeltaTex_).
		if (!compact || includeCpuStagingInputs)
			total += 6u * px * bR32 + 1u * px * bRG32;
		else if (includeRealTimeInternalOutputs)
			total += 2u * px * bR32 + 1u * px * bRG32;
		if (includeChroma)
			total += EstimatedChromaVramBytes(w, h);
		return total;
	}

	VpSkeleton::VramUser TdV2GpuEngine::MakeVramUserFor(
		int lumaW, int lumaH, DeliveredChromaFormat deliv, ChromaSubsampling coded,
		int cellPx, Preset preset,
		bool includeRealTimeInternalOutputs, bool includeCpuStagingInputs,
		bool includeTwoFrameStatsPool,
		bool includeAnchoredCarry,
		bool includeLumaWeightsExport,
		bool includeRegionStagingInputs,
		bool includeBandRing,
		bool useNorm16Bands,
		uint64_t lateCarryBytes,
		bool includeAsymmetricBlindC,
		bool includeFocusMapBokehGate)
	{
		VpSkeleton::VramUser u;
		u.id = VpSkeleton::kUserTemporalDetail;
		u.name = VpSkeleton::VramUserName(VpSkeleton::kUserTemporalDetail);
		u.tier = VpSkeleton::Tier::T1;
		u.shedOrder = 0;
		u.lossless = false;
		const uint64_t lumaBytes = EstimatedPersistentVramBytes(
			lumaW, lumaH, cellPx, preset, false, includeRealTimeInternalOutputs, includeCpuStagingInputs,
			includeTwoFrameStatsPool, includeAnchoredCarry, includeLumaWeightsExport,
			includeRegionStagingInputs, includeBandRing, useNorm16Bands, false, includeAsymmetricBlindC,
			includeFocusMapBokehGate);
		const uint64_t chromaBytes = EstimatedChromaVramBytesFor(lumaW, lumaH, deliv, coded);
		Detail::AppendTdVramShedLevels(u, lumaBytes, chromaBytes, lateCarryBytes);
		return u;
	}

	VpSkeleton::VramUser TdV2GpuEngine::MakeVramUserForConfig(
		int lumaW, int lumaH, DeliveredChromaFormat deliv, ChromaSubsampling coded,
		const Config& cfg,
		bool includeRealTimeInternalOutputs, bool includeCpuStagingInputs,
		uint64_t lateCarryBytes)
	{
		return MakeVramUserFor(
			lumaW, lumaH, deliv, coded, cfg.cellPx, Detail::BandStoragePreset(cfg),
			includeRealTimeInternalOutputs, includeCpuStagingInputs,
			cfg.enableTwoFrameSameRoleStatsPool,
			cfg.enableAnchoredCarry,
			cfg.chromaReuseLumaWeights,
			cfg.enableRegionTailoring || cfg.enableRegionDeband,
			BandRingActiveForDims(cfg, lumaW, lumaH),
			ShouldUseNorm16Bands(cfg),
			lateCarryBytes,
			cfg.enableAsymmetricBlindC,
			cfg.enableFocusMapBokehGate);
	}

	uint64_t TdV2GpuEngine::EstimatedVramBytes(
		int w, int h, int cellPx, Preset preset,
		bool includeChroma, bool includeRealTimeInternalOutputs,
		bool includeCpuStagingInputs,
		bool includeTwoFrameStatsPool,
		bool includeAnchoredCarry,
		bool includeLumaWeightsExport,
		bool includeRegionStagingInputs,
		bool includeBandRing,
		bool useNorm16Bands)
	{
		return EstimatedPersistentVramBytes(
			w, h, cellPx, preset, includeChroma, includeRealTimeInternalOutputs, includeCpuStagingInputs,
			includeTwoFrameStatsPool, includeAnchoredCarry, includeLumaWeightsExport,
			includeRegionStagingInputs, includeBandRing, useNorm16Bands) +
		       EstimatedScratchVramBytes(w, h, cellPx, preset, useNorm16Bands);
	}

	VpSkeleton::VramUser TdV2GpuEngine::MakeVramUser(
		int w, int h, int cellPx, Preset preset,
		bool includeChroma, bool includeRealTimeInternalOutputs,
		bool includeCpuStagingInputs,
		bool includeTwoFrameStatsPool,
		bool includeAnchoredCarry,
		bool includeLumaWeightsExport,
		bool includeRegionStagingInputs,
		bool includeBandRing,
		bool useNorm16Bands,
		uint64_t lateCarryBytes)
	{
		VpSkeleton::VramUser u;
		u.id = VpSkeleton::kUserTemporalDetail;
		u.name = VpSkeleton::VramUserName(VpSkeleton::kUserTemporalDetail);
		u.tier = VpSkeleton::Tier::T1;
		u.shedOrder = 0;
		u.lossless = false;
		const uint64_t lumaBytes = EstimatedPersistentVramBytes(
			w, h, cellPx, preset, false, includeRealTimeInternalOutputs, includeCpuStagingInputs,
			includeTwoFrameStatsPool, includeAnchoredCarry, includeLumaWeightsExport,
			includeRegionStagingInputs, includeBandRing, useNorm16Bands);
		const uint64_t chromaBytes = includeChroma ? EstimatedChromaVramBytes(w, h) : 0;
		Detail::AppendTdVramShedLevels(u, lumaBytes, chromaBytes, lateCarryBytes);
		return u;
	}

	uint64_t TdV2GpuEngine::AllocatedPersistentLumaVramBytes() const
	{
		uint64_t total = 0;
		for (pl_tex t : {
			carryCleanTex_, anchorCleanTex_, anchorBarredTex_[0], anchorBarredTex_[1], anchorPrecTex_[0], anchorPrecTex_[1], cellDriftTex_,
			inRecYTex_, inCleanYTex_, inRefCleanTex_, inCodecModelPbTex_,
			inMotionVecTex_, inMotionMetaTex_, inCellPriorTex_, inFaceMaskTex_, inFastObjectMaskTex_,
			inAnchorCompMvTex_, inDirectP2pMvTex_,
			inRegionFocusTex_, inRegionPriorsTex_, inEdgeMapTex_, cellRegionAuxTex_, cellRefBandEnergyTex_, bandRingFiniteTex_,
			outYTex_, outCleanTex_, outDeltaTex_, outTdMapsTex_,
			outDiagFlagsTex_, outGuardCellTex_, guardDilTex_, outWarpDiagTex_, outLumaCellWeightsTex_,
			outLumaCellDiagCTex_, outLumaMotionGateTex_, outLumaFocusMapTex_,
			ebPriorTex_, ebPriorRawTex_, ebScratchTex_, ebHistTex_[0], ebHistTex_[1], counterSummaryTex_[0], counterSummaryTex_[1],
			prevRoleStatsTex_[0], prevRoleStatsTex_[1], prevRoleStatsTex_[2],
			prevRoleRefEnergyTex_[0], prevRoleRefEnergyTex_[1], prevRoleRefEnergyTex_[2],
			dummySampledTex_[0], dummySampledTex_[1], dummySampledTex_[2], dummySampledTex_[3] })
		{
			total += VpSkeleton::TexBytesOf(t);
		}
		for (const BandRingSlot& slot : bandRing_)
		{
			total += VpSkeleton::TexBytesOf(slot.fullTex);
			total += VpSkeleton::TexBytesOf(slot.mhTex);
			total += VpSkeleton::TexBytesOf(slot.ld3Tex);
		}
		return total;
	}

	void TdV2GpuEngine::InvalidateBandRingSeq(uint64_t seq)
	{
		if (seq == kInvalidBandRingSeq)
			return;
		for (BandRingSlot& s : bandRing_)
		{
			if (s.valid && s.seq == seq && !s.boundInRender)
			{
				s.valid = false;
				s.seq = 0;
				s.srcTex = nullptr;
				s.sourceBits = 0;
				s.topSigma = 0.0;
			}
		}
	}

	void TdV2GpuEngine::FlushBandRingCache(pl_gpu gpu)
	{
		if (gpu != nullptr && ownerGpu_ != nullptr && ownerGpu_ != gpu)
		{
			Release(nullptr);
			return;
		}
		const bool canDestroy = (gpu != nullptr) && (ownerGpu_ == nullptr || ownerGpu_ == gpu);
		for (BandRingSlot& s : bandRing_)
		{
			s.valid = false;
			s.seq = 0;
			s.srcTex = nullptr;
			s.w = 0;
			s.h = 0;
			s.sourceBits = 0;
			s.topSigma = 0.0;
			s.inCodeScale = 1.0;
			s.inCodeAffine = true;
			s.active = ActiveRect{};
			s.compact = false;
			s.norm16 = false;
			s.boundInRender = false;
			s.lruTick = 0;
			if (canDestroy)
			{
				if (s.fullTex != nullptr) pl_tex_destroy(gpu, &s.fullTex);
				if (s.mhTex != nullptr) pl_tex_destroy(gpu, &s.mhTex);
				if (s.ld3Tex != nullptr) pl_tex_destroy(gpu, &s.ld3Tex);
			}
		}
	}

	uint64_t TdV2GpuEngine::AllocatedPersistentChromaVramBytes() const
	{
		uint64_t total = 0;
		for (pl_tex t : {
			chromaCodedDeltaTex_, chromaDelivUvTex_, chromaDelivRgbTex_,
			chromaOutUvTex_, chromaOutRgbTex_, chromaOutDeltaTex_ })
		{
			total += VpSkeleton::TexBytesOf(t);
		}
		return total;
	}

	uint64_t TdV2GpuEngine::AllocatedPersistentVramBytes() const
	{
		return AllocatedPersistentLumaVramBytes() + AllocatedPersistentChromaVramBytes();
	}

	bool TdV2GpuEngine::HasReleasableGpuResources() const
	{
		if (AllocatedPersistentVramBytes() > 0u || paramSsboPool_.AnyAllocated())
			return true;
		for (pl_tex t : {
			privCurBands_, privRefBands_[0], privRefBands_[1], privRefBands_[2], privBandTmpH_,
			privCurBandsMH_, privRefBandsMH_[0], privRefBandsMH_[1], privRefBandsMH_[2],
			privCurBandsLD3_, privRefBandsLD3_[0], privRefBandsLD3_[1], privRefBandsLD3_[2], privBandHalfTmp_,
			privWarpedVal_, privRefFlags_[0], privRefFlags_[1],
			privDeltaScratch_, privFineDiffScratch_, privDeltaPocsScratch_,
			privMotionGate_, privCellWeights_, privCellDiagC_, privCellStats_, privCellFocus_ })
		{
			if (t != nullptr)
				return true;
		}
		return false;
	}

	bool TdV2GpuEngine::EnsurePrivateScratch(pl_gpu gpu, int w, int h, int wHalf, int hHalf, int cw, int ch, bool compactBands, bool useNorm16Bands,
	                          pl_fmt fmtR16, pl_fmt fmtR32, pl_fmt fmtBandRG, pl_fmt fmtRG32, pl_fmt fmtRGBA32, ScratchSet& out)
	{
		bool ok = (compactBands || Detail::EnsureTex(gpu, privWarpedVal_, w, h, useNorm16Bands ? fmtR16 : fmtR32, true, true, false, false)) &&
		          Detail::EnsureTex(gpu, privRefFlags_[0], w, h, fmtR16, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privRefFlags_[1], w, h, fmtR16, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privDeltaScratch_, w, h, useNorm16Bands ? fmtR32 : fmtRG32, true, true, false, false) &&
		          (!useNorm16Bands || Detail::EnsureTex(gpu, privFineDiffScratch_, w, h, fmtR32, true, true, false, false)) &&
		          Detail::EnsureTex(gpu, privMotionGate_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privCellWeights_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privCellDiagC_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privCellStats_, 3 * cw, 3 * ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privCellFocus_, cw, ch, fmtRGBA32, true, true, false, false);
		if (ok && compactBands)
		{
			// H7 + SC-06: FP32 RG32F by default, or 16-bit normalized integer RG16 in RealTime when sourceBits <= 12 (never FP16).
			ok = Detail::EnsureTex(gpu, privCurBandsMH_, w, h, fmtBandRG, true, true, false, false) &&
			     Detail::EnsureTex(gpu, privCurBandsLD3_, wHalf, hHalf, fmtBandRG, true, true, false, false) &&
			     Detail::EnsureTex(gpu, privBandHalfTmp_, wHalf, hHalf, fmtBandRG, true, true, false, false);
			for (int i = 0; i < kMaxGpuRefs && ok; ++i)
			{
				ok = Detail::EnsureTex(gpu, privRefBandsMH_[i], w, h, fmtBandRG, true, true, false, false) &&
				     Detail::EnsureTex(gpu, privRefBandsLD3_[i], wHalf, hHalf, fmtBandRG, true, true, false, false);
			}
		}
		else if (ok)
		{
			ok = Detail::EnsureTex(gpu, privCurBands_, w, h, fmtRGBA32, true, true, false, false) &&
			     Detail::EnsureTex(gpu, privBandTmpH_, w, h, fmtRGBA32, true, true, false, false);
			for (int i = 0; i < kMaxGpuRefs && ok; ++i)
				ok = Detail::EnsureTex(gpu, privRefBands_[i], w, h, fmtRGBA32, true, true, false, false);
		}
		if (!ok)
			return false;

		out.warpedVal = compactBands ? nullptr : privWarpedVal_;
		out.refFlags[0] = privRefFlags_[0];
		out.refFlags[1] = privRefFlags_[1];
		out.deltaScratch = privDeltaScratch_;
		out.fineDiffScratch = useNorm16Bands ? privFineDiffScratch_ : nullptr;
		out.deltaScratchIsPackedR32F = useNorm16Bands;
		out.motionGate = privMotionGate_;
		out.cellWeights = privCellWeights_;
		out.cellDiagC = privCellDiagC_;
		out.cellStats = privCellStats_;
		out.cellFocus = privCellFocus_;
		if (compactBands)
		{
			out.curBandsMH = privCurBandsMH_;
			out.curBandsLD3 = privCurBandsLD3_;
			out.bandHalfTmp = privBandHalfTmp_;
			for (int i = 0; i < kMaxGpuRefs; ++i)
			{
				out.refBandsMH[i] = privRefBandsMH_[i];
				out.refBandsLD3[i] = privRefBandsLD3_[i];
			}
		}
		else
		{
			out.curBands = privCurBands_;
			out.bandTmpH = privBandTmpH_;
			for (int i = 0; i < kMaxGpuRefs; ++i)
				out.refBands[i] = privRefBands_[i];
		}
		return true;
	}

	void TdV2GpuEngine::DestroyPrivateScratch(pl_gpu gpu)
	{
		if (!gpu)
			return;
		for (pl_tex* t : {
			&privCurBands_, &privRefBands_[0], &privRefBands_[1], &privRefBands_[2], &privBandTmpH_,
			&privCurBandsMH_, &privRefBandsMH_[0], &privRefBandsMH_[1], &privRefBandsMH_[2],
			&privCurBandsLD3_, &privRefBandsLD3_[0], &privRefBandsLD3_[1], &privRefBandsLD3_[2], &privBandHalfTmp_,
			&privWarpedVal_, &privRefFlags_[0], &privRefFlags_[1],
			&privDeltaScratch_, &privFineDiffScratch_, &privDeltaPocsScratch_,
			&privMotionGate_, &privCellWeights_, &privCellDiagC_, &privCellStats_, &privCellFocus_ })
		{
			if (*t != nullptr)
				pl_tex_destroy(gpu, t);
		}
	}

	bool TdV2GpuEngine::EnsureDummySampledTex(pl_gpu gpu, pl_fmt fmtRGBA32)
	{
		if (!gpu || !fmtRGBA32)
			return false;
		static const float kZero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		for (int i = 0; i < 4; ++i)
		{
			const bool wasNull = (dummySampledTex_[i] == nullptr);
			if (!Detail::EnsureTex(gpu, dummySampledTex_[i], 1, 1, fmtRGBA32, true, false, true, false))
				return false;
			if (wasNull && !Detail::UploadFloats(gpu, dummySampledTex_[i], kZero4))
				return false;
		}
		return true;
	}

	void TdV2GpuEngine::RecordAnchorSampleSig(const TdV2Plane& plane)
	{
		anchorSampleSig_.clear();
		hasAnchorSampleSig_ = false;
		anchorSampleW_ = 0;
		anchorSampleH_ = 0;
		if (plane.Empty())
			return;
		anchorSampleSig_ = plane.v;
		anchorSampleW_ = plane.w;
		anchorSampleH_ = plane.h;
		hasAnchorSampleSig_ = !anchorSampleSig_.empty();
	}

	bool TdV2GpuEngine::MatchesAnchorSampleSig(const TdV2Plane& plane) const
	{
		if (!hasAnchorSampleSig_ || plane.Empty() || plane.w != anchorSampleW_ || plane.h != anchorSampleH_)
			return false;
		const size_t n = plane.v.size();
		if (n != anchorSampleSig_.size())
			return false;
		const size_t stride = (std::max<size_t>)(1u, n / 64u);
		for (size_t i = 0; i < n; i += stride)
		{
			if (!(std::fabs(plane.v[i] - anchorSampleSig_[i]) <= 1e-6))
				return false;
		}
		for (size_t i = 0; i < n; ++i)
		{
			if (!(std::fabs(plane.v[i] - anchorSampleSig_[i]) <= 1e-6))
				return false;
		}
		return true;
	}

} // namespace Gpu
} // namespace TdV2
