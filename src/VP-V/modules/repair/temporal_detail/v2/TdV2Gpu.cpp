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
	namespace
	{
		struct LumaStaticPhysics
		{
			BandWhiteNoiseGains gains;
			double gainMD3 = 0.0;
			double fSharp = 0.0;
			double fDefocus = 0.0;
			double fShiftDelta = 0.0;
			double hmPeakF = 0.0;
			double a2PeakMidSq = 0.0;
			double naturalHM = 1.0;
			double pixelBoundSigma = 0.0;
			double deadZoneStepScale = 0.0;
			int rFine = 0;
			int rLow = 0;
			int rHLow = 0;
			int rFDiff = 0;
			int rHDiff = 0;
		};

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

		bool ClearTexZeroRgba32(pl_gpu gpu, pl_tex tex, const float* fallbackZeros)
		{
			if (!gpu || !tex)
				return false;
			if (tex->params.blit_dst)
			{
				const float zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				pl_tex_clear(gpu, tex, zero4);
				return true;
			}
			return Detail::UploadFloats(gpu, tex, fallbackZeros);
		}
	} // namespace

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
			bool useNorm16Bands)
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
					// SC-06: 16-bit normalized integer (RG16) band storage for sourceBits <= 12 (50% less band VRAM & bandwidth; NEVER FP16!).
					pushReq(uw, uh, VpSkeleton::TexFormat::RG16, 4);         // curBandsMH, refBandsMH[0..2]
					pushReq(wHalf, hHalf, VpSkeleton::TexFormat::RG16, 5);   // curBandsLD3, refBandsLD3[0..2], bandHalfTmp
					pushReq(uw, uh, VpSkeleton::TexFormat::RG32F, 2);        // deltaScratch + deltaOutScratch (strictly FP32; eliminates persistent outDeltaTex_!)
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
			if (norm16)
			{
				pushReq(uw, uh, VpSkeleton::TexFormat::R16, 3);          // warpedVal (R16 UNORM) + refFlags[0..1]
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
		if (ClampHBandTopSigma(cfg.hBandTopSigma) != ClampHBandTopSigma(cfg_.hBandTopSigma))
		{
			for (BandRingSlot& s : bandRing_)
			{
				s.valid = false;
				s.srcTex = nullptr;
				s.seq = 0;
				s.topSigma = 0.0;
			}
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
		carrySeq_ = kInvalidBandRingSeq;
		hasAnchor_ = false;
		anchorW_ = 0;
		anchorH_ = 0;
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
		hasLastSeq_ = false;
		lastSeq_ = 0;
		elapsedSec_ = 0.0;
		a2eHistory_.Reset();
		for (auto& hRef : a2eHistoryPerRef_)
			hRef.Reset();
		gpuEbHistoryWarm_ = false;
		ebHistSlot_ = 0;
		ebHistWriteIdx_ = 0;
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
				&ebPriorTex_, &ebPriorRawTex_, &ebScratchTex_, &ebHistTex_[0], &ebHistTex_[1], &counterSummaryTex_[0], &counterSummaryTex_[1], &prevRoleStatsTex_[0], &prevRoleStatsTex_[1], &prevRoleStatsTex_[2],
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
				&privDeltaScratch_, &privDeltaOutScratch_,
				&privMotionGate_, &privCellWeights_, &privCellDiagC_, &privCellStats_, &privCellFocus_,
				&ebPriorTex_, &ebPriorRawTex_, &ebScratchTex_, &ebHistTex_[0], &ebHistTex_[1], &counterSummaryTex_[0], &counterSummaryTex_[1], &prevRoleStatsTex_[0], &prevRoleStatsTex_[1], &prevRoleStatsTex_[2],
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
		bool useNorm16Bands)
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
		return Detail::BuildArenaRequests(w, h, cellPx, preset, effNorm16);
	}

	std::vector<VpSkeleton::ArenaRequest> TdV2GpuEngine::ArenaRequestsForConfig(
		pl_gpu gpu, int w, int h, const Config& cfg)
	{
		return ArenaRequests(gpu, w, h, cfg.cellPx, Detail::BandStoragePreset(cfg), ShouldUseNorm16Bands(cfg));
	}

	uint64_t TdV2GpuEngine::EstimatedScratchVramBytes(
		int w, int h, int cellPx, Preset preset,
		bool useNorm16Bands)
	{
		uint64_t total = 0;
		for (const VpSkeleton::ArenaRequest& r : Detail::BuildArenaRequests(w, h, cellPx, preset, useNorm16Bands))
			total += VpSkeleton::ShapeBytes(r.shape) * static_cast<uint64_t>(r.count);
		return total;
	}

	uint64_t TdV2GpuEngine::EstimatedScratchVramBytesForConfig(int w, int h, const Config& cfg)
	{
		return EstimatedScratchVramBytes(w, h, cfg.cellPx, Detail::BandStoragePreset(cfg), ShouldUseNorm16Bands(cfg));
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
		total += 2u * cells * bRGBA32;          // cellRefBandEnergyTex_ (2*cw x ch RGBA32F for Pass 4 Parseval deficit + bokehFocusConf)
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
			total += (3u * 9u * cells) * bRGBA32; // prevRoleStatsTex_[0..2] (UPG-MED-3)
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
			cfg.enableBandRingCache,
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
			privDeltaScratch_, privDeltaOutScratch_,
			privMotionGate_, privCellWeights_, privCellDiagC_, privCellStats_, privCellFocus_ })
		{
			if (t != nullptr)
				return true;
		}
		return false;
	}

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
		pl_tex curCleanTex = hasClean ? in.cleanYTex : in.receivedYTex;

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
		if (hasClean && !checkTexDim(in.cleanYTex, w, h))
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

		auto getSeedStaticGeom = [&]() -> const std::string&
		{
			const SeedHeaderKey sk{ w, h, out.cellsW, out.cellsH, cellPx };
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
				if (!VpvGpu::Pass(dispatch, passName, hdr, Shaders::kPassSeedCopy,
				                  d, nd, nullptr, 0, Detail::GroupsFor(w, 16), Detail::GroupsFor(h, 16), 0, 16, 16))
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
		const bool allowRepeatSameSeq = in.isPulldownRepeat && hasLastSeq_ && (in.seq == lastSeq_);
		const bool seqDiscontinuous = !isAuxLumaPass && !allowRepeatSameSeq &&
			(hasCarry_ || hasAnchor_) && hasLastSeq_ &&
			!(in.seq == 0 && lastSeq_ == 0) &&
			(in.seq != lastSeq_ + 1);
		const bool dimChanged = (hasCarry_ && (carryW_ != w || carryH_ != h)) ||
		                        (hasAnchor_ && (anchorW_ != w || anchorH_ != h));
		if (effectiveCut || seqDiscontinuous || dimChanged)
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
				standIns->Engage(StandInKind::NoSplitFineBandUntouched, "TdV2GpuEngine::ProcessFrameGpu no split: fine band untouched");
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
		if (hasAnchor_ && (anchorAgeFrames_ > maxAnchorAge || anchorW_ != w || anchorH_ != h))
		{
			hasAnchor_ = false;
			anchorW_ = 0;
			anchorH_ = 0;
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

				if (!VpvGpu::Pass(dispatch, "td_v2_p0_seed_copy", hdr, Shaders::kPassSeedCopy,
				                  d, nDescs, nullptr, 0, Detail::GroupsFor(w, 16), Detail::GroupsFor(h, 16), 0, 16, 16))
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
				carrySeq_ = in.seq;
			}
						if (!carryWritesAllowed && in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive)
				++out.noSplitCarrySkips; // P-TD C8: anchor/bank not re-seeded without a split
			if (in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive && !in.isPulldownRepeat && carryWritesAllowed)
			{
				if (Detail::EnsureTex(gpu, anchorCleanTex_, w, h, fmtR32, true, true, false, false))
				{
					pl_shader_desc da[2] = {
						VpvGpu::Sampled("src_plane", curCleanTex),
						VpvGpu::Storage("dst_plane", anchorCleanTex_)
					};
					if (VpvGpu::Pass(dispatch, "td_v2_p0_anchor_seed",
					                 getSeedStaticGeom(),
					                 Shaders::kPassCopyPlaneR32, da, 2, nullptr, 0,
					                 Detail::GroupsFor(w, 16), Detail::GroupsFor(h, 16), 0, 16, 16))
					{
						++seedDispatches;
						out.dispatchCount = seedDispatches;
						lastDispatchCount_ = seedDispatches;
						hasAnchor_ = true;
						anchorW_ = w;
						anchorH_ = h;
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

	GpuProcessResult TdV2GpuEngine::ProcessFrame(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const FrameProcessInput& in,
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
		StandInRegistry* standIns,
		const std::vector<uint8_t>* faceMaskOverride)
	{
		GpuProcessResult res;
		lastDispatchCount_ = 0;
		scratchShort_ = false;
		lastError_.clear();
		lastLumaActiveRefCount_ = 0;
		lastLumaRefRoles_[0] = -1;
		lastLumaRefRoles_[1] = -1;
		lastLumaRefRoles_[2] = -1;
		lastLumaFocusMapValid_ = false;

		const int w = in.receivedY.w;
		const int h = in.receivedY.h;
		res.outputY = in.receivedY;

		if (gpu != nullptr && ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);

		// Mode::Off -> reset any stale carry so Off->On never blends stale history, ZERO GPU dispatches, byte-identical passthrough.
		if (!cfg_.IsEnabled())
		{
			if (hasCarry_)
			{
				ResetCarry(gpu);
				res.carryReset = true;
			}
			if (w > 0 && h > 0 && !in.receivedY.Empty())
			{
				const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
				res.cellsW = (w + cellPx - 1) / cellPx;
				res.cellsH = (h + cellPx - 1) / cellPx;
				res.tdMaps.resize(static_cast<size_t>(res.cellsW) * static_cast<size_t>(res.cellsH));
				res.tdDelta = TdV2Plane(w, h, 0.0);
				res.outputClean = in.receivedY;
			}
			res.succeeded = true;
			return res;
		}

		auto failVisible = [&](const std::string& msg, StandInKind kind) -> GpuProcessResult
		{
			lastError_ = msg;
			res.lastError = msg;
			res.succeeded = false;
			++failures_;
			if (standIns != nullptr)
				standIns->Engage(kind, msg.c_str());
			return res;
		};

		if (w <= 0 || h <= 0 || in.receivedY.Empty())
			return failVisible("TdV2GpuEngine empty receivedY input", StandInKind::GpuDispatchFailed);

		const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
		const int grainCellPx = cfg_.grainCellPx > 0 ? cfg_.grainCellPx : cellPx;
		res.cellsW = (w + cellPx - 1) / cellPx;
		res.cellsH = (h + cellPx - 1) / cellPx;
		const size_t numCells = static_cast<size_t>(res.cellsW) * static_cast<size_t>(res.cellsH);
		res.tdMaps.resize(numCells);
		res.tdDelta = TdV2Plane(w, h, 0.0);

		if (gpu == nullptr || dispatch == nullptr)
			return failVisible("TdV2GpuEngine null pl_gpu or pl_dispatch", StandInKind::GpuDispatchFailed);
		if (ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);
		ownerGpu_ = gpu;

		if (!(PeakCodeForBits(cfg_.sourceBits) > 0.0) || !in.psdShape.IsValid())
		{
			ResetCarry(gpu);
			res.carryReset = true;
			res.nonFiniteCells = numCells;
			return failVisible(
				!(PeakCodeForBits(cfg_.sourceBits) > 0.0)
					? "TdV2GpuEngine invalid sourceBits"
					: "TdV2GpuEngine invalid/non-finite psdShape",
				StandInKind::NonFiniteClosure);
		}

		if (cfg_.enableLongAnchor && standIns != nullptr)
			standIns->Engage(StandInKind::LongPairDrift, "enableLongAnchor requested; 1-session long pair pending");

		bool fadeNonFinite = false;
		const double effFadeKeep = ResolveFadeKeep(in.fadeKeep, fadeNonFinite);
		if (fadeNonFinite)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine non-finite fadeKeep; failing closed to 0.0");
			res.nonFiniteCells = numCells;
		}
		const bool isFadeActive = (effFadeKeep > 0.0 && effFadeKeep < 1.0);
		const bool effectiveCut = in.isCutOrSpanInvalid || (effFadeKeep <= 0.0);

		// s3.5 Resync / Discontinuity / Seek: full cold-start flush WITHOUT seeding frame 0!
		if (in.isResync)
		{
			ResetCarry(gpu);
			res.carryReset = true;
			res.resyncReset = true;
			hasLastSeq_ = true;
			lastSeq_ = in.seq;
			res.succeeded = true;
			return res;
		}

		// s3.5 Flash / Strobe (P4): preserve pre-flash bank & carry untouched; abstain cleanly (K = 0)!
		if (in.isFlash && !effectiveCut)
		{
			res.flashAbstained = true;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::FlashFrameAbstained, "TdV2GpuEngine P4 flash abstained (K=0, bank preserved)");
			if (hasAnchor_ && !in.isPulldownRepeat)
			{
				++anchorAgeFrames_;
				BreakAnchorHomographyOnFlash(anchorHomography_);
			}
			hasLastSeq_ = true;
			lastSeq_ = in.seq;
			res.succeeded = true;
			return res;
		}

		// H6: Cut / invalid span, fadeKeep <= 0, resolution change, seek, or non-consecutive frame sequence resets carry AND anchor!
		const bool hasPersistentTemporalState = hasCarry_ || hasAnchor_;
		const bool seqDiscontinuous = hasPersistentTemporalState && hasLastSeq_ &&
			!(in.seq == 0 && lastSeq_ == 0) &&
			(in.seq != lastSeq_ + 1);
		const bool dimChanged = (hasCarry_ && (carryW_ != w || carryH_ != h)) ||
		                        (hasAnchor_ && (anchorW_ != w || anchorH_ != h));
		if (effectiveCut || seqDiscontinuous || dimChanged)
		{
			ResetCarry(gpu);
			res.carryReset = true;
		}
		if (isFadeActive && cfg_.enableDpbDetailBankV2 && standIns != nullptr)
			standIns->Engage(StandInKind::CadenceSuspendedFade, "TdV2GpuEngine U7 fade active (bank frozen)");
		if (in.isPulldownRepeat)
			res.pulldownRepeatSkipped = true;

		// Validate receivedY finite upfront (matches TdV2ReferenceEngine fail-closed behavior).
		for (double val : in.receivedY.v)
		{
			if (!std::isfinite(val))
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine non-finite receivedY");
				ResetCarry(gpu);
				res.carryReset = true;
				res.nonFiniteCells = numCells;
				res.succeeded = true;
				return res;
			}
		}

		const ActiveRect active = in.activeRect.Empty()
			? ActiveRect::Full(w, h)
			: in.activeRect.ClampedTo(w, h);

		// Layer 1: Grain-free clean validation (ownGrain = recY - curClean is computed on GPU in fused Pass 4!).
		const bool hasCleanSplit = (in.hasCleanSplit && !in.cleanY.Empty() && in.cleanY.w == w && in.cleanY.h == h);
		if (hasCleanSplit)
		{
			for (double cv : in.cleanY.v)
			{
				if (!std::isfinite(cv))
				{
					if (standIns != nullptr)
						standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine non-finite cleanY");
					ResetCarry(gpu);
					res.carryReset = true;
					res.nonFiniteCells = numCells;
					res.succeeded = true;
					return res;
				}
			}
			res.outputClean = in.cleanY;
		}
		else
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::P10gGrainSeparator, "no upstream P10g split supplied");
			res.outputClean = in.receivedY;
		}

		// P-TD C8/C8b (owner 12-05 O2): no upstream split -> receivedY (grain included) is NOT written to carry/anchor/bank,
		// the existing carry is invalidated and the fine band stays untouched (per-frame L+M-only).
		const bool carryWritesAllowed = hasCleanSplit;
		if (!hasCleanSplit)
		{
			res.noSplitFineBandUntouched = true;
			hasCarry_ = false;
			if (standIns != nullptr)
			{
				standIns->Engage(StandInKind::NoSplitFineBandUntouched, "TdV2GpuEngine::ProcessFrame no split: fine band untouched");
				standIns->Engage(StandInKind::NoSplitCarryAndBankSkipped, "TdV2GpuEngine::ProcessFrame no split: carry/bank skipped");
			}
		}

		const TdV2Plane& curCleanPlane = hasCleanSplit ? in.cleanY : in.receivedY;

		const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		const pl_fmt fmtTdMaps = VpSkeleton::PlTexBackend::FindFormat(gpu, kTdMapsTexFormat);
		if (!fmtR32 || !fmtRG32 || !fmtRGBA32 || !fmtTdMaps)
		{
			const bool hadCarry = hasCarry_;
			ResetCarry(gpu);
			res.carryReset = res.carryReset || hadCarry;
			return failVisible("TdV2GpuEngine required texture formats unsupported on pl_gpu", StandInKind::GpuDispatchFailed);
		}

		// Assemble active references BEFORE acquiring ScratchArena or full IO textures so seed/cut frames
		// (refCount == 0, 0 dispatches) never needlessly allocate scratch or trip GpuScratchShortage (M3).
		std::array<ActiveRefSpec, kMaxGpuRefs> refSpecs{};
		int refCount = 0;

		auto tryAddRefSpec = [&](const TdV2Plane* refClean, bool useCarry, int motionSlot, int refRole, const CellMotionField* mf, bool exactCopy,
		                         const Homography3x3& camH = Homography3x3{}, pl_tex explicitGpuTex = nullptr,
		                         const std::vector<double>* focusConf = nullptr,
		                         int frameSpan = 1) -> bool
		{
			if (!useCarry && explicitGpuTex == nullptr)
			{
				if (refClean == nullptr || refClean->Empty() || refClean->w != w || refClean->h != h)
					return false;
			}
			else if (useCarry && (!hasCarry_ || carryW_ != w || carryH_ != h || carryCleanTex_ == nullptr))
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
			spec.cpuClean = refClean;
			spec.gpuCleanTex = useCarry ? carryCleanTex_ : explicitGpuTex;
			spec.useGpuCarry = useCarry || (explicitGpuTex != nullptr);
			spec.motionSlot = motionSlot;
			spec.refRole = refRole;
			spec.frameSpan = NormalizeFrameSpan(frameSpan);
			spec.isExactCopy = exactCopy;
			spec.cameraHomography = camH;
			spec.focusConfidence = focusConf;

			if (mf == nullptr)
			{
				// H9 (plan s1.2 L108 L4): NEVER synthesize whole-frame Still blend when motion field is missing!
				++res.motionStandInRefs;
				if (standIns != nullptr)
				{
					standIns->Engage(StandInKind::MissingMotionNoWholeBlend, "null motion field; ref skipped (no whole-frame Still blend)");
					standIns->Engage(StandInKind::MotionFieldStandIn, "null motion field; ref skipped");
				}
				return false;
			}
			else if (!mf->IsWellFormed(res.cellsW, res.cellsH))
			{
				++res.motionStandInRefs;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::MotionFieldStandIn, "dimension-mismatched motion field; ref rejected");
				return false;
			}
			else
			{
				spec.motion = mf;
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
		if (hasAnchor_ && (anchorAgeFrames_ > maxAnchorAge || anchorW_ != w || anchorH_ != h))
		{
			hasAnchor_ = false;
			anchorW_ = 0;
			anchorH_ = 0;
			anchorAgeFrames_ = 0;
			anchorHomography_ = Homography3x3{};
		}

		// Pass 3C / PROD-9.5: Compose single-resample camera homography H_{cur->key} on unique non-repeat frames;
		// any missing/invalid/singular step invalidates the chain cleanly until re-anchor.
		if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking &&
		    hasAnchor_ && !in.isPulldownRepeat)
		{
			if (!AdvanceAnchorHomography(anchorHomography_, in.stepCameraHomography, anchorAgeFrames_,
			                             active.x0, active.y0, active.x1, active.y1) &&
			    standIns != nullptr)
			{
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine composed anchorHomography degenerate/non-finite");
			}
		}

		// Pass 3A adaptive-K & budget-protection controller (HIGH-3: 1:1 CPU parity on covMf, camera-relative speed & enableHardFbOcclusionGate!).
		double activeTileFracCpu = 1.0;
		if (in.activeTileFractionOverride >= 0.0 && std::isfinite(in.activeTileFractionOverride))
		{
			activeTileFracCpu = RampMath::Clamp01(in.activeTileFractionOverride);
		}
		else if (numCells > 0)
		{
			const CellMotionField* covMf = (in.prevPeak.motion != nullptr && in.prevPeak.motion->IsWellFormed(res.cellsW, res.cellsH))
				? in.prevPeak.motion
				: ((in.nextPeak.motion != nullptr && in.nextPeak.motion->IsWellFormed(res.cellsW, res.cellsH))
					? in.nextPeak.motion
					: nullptr);
			size_t actC = 0;
			for (int cy = 0; cy < res.cellsH; ++cy)
			{
				const int py0 = cy * cellPx;
				const int py1 = (std::min)(h, py0 + cellPx);
				if (py1 <= active.y0 || py0 >= active.y1) continue;
				for (int cx = 0; cx < res.cellsW; ++cx)
				{
					const int px0 = cx * cellPx;
					const int px1 = (std::min)(w, px0 + cellPx);
					if (px1 <= active.x0 || px0 >= active.x1) continue;
					const size_t ci = static_cast<size_t>(cy) * res.cellsW + cx;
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
			activeTileFracCpu = static_cast<double>(actC) / static_cast<double>(numCells);
		}
		bool anyPerRefWarmCpu = false;
		if (cfg_.enableAsymmetricBlindC)
		{
			for (const auto& h : a2eHistoryPerRef_)
				if (h.HasValidHistory()) { anyPerRefWarmCpu = true; break; }
		}
		const bool a2eWarmCpu = a2eHistory_.HasValidHistory() || anyPerRefWarmCpu || in.hasStepPrior;
		const AdaptiveKDecision adaptiveKCpu = ResolveAdaptiveKCap(
			cfg_, w, h, static_cast<int>(in.frameRole), in.isConfirmedPeak, activeTileFracCpu, coverageAdaptiveState_, a2eWarmCpu);
		res.activeTileFraction = adaptiveKCpu.activeTileFraction;
		res.effectiveKCap = adaptiveKCpu.maxExternalRefs;
		res.auto4k60SingleRefActive = adaptiveKCpu.auto4k60Active;
		res.roleAdaptiveKReduced = adaptiveKCpu.roleAdaptiveReduced;
		res.coverageAdaptiveKCapped = adaptiveKCpu.coverageAdaptiveCapped;
		if (standIns != nullptr)
		{
			if (adaptiveKCpu.auto4k60Active)
				standIns->Engage(StandInKind::Auto4k60SingleRefCap, "4K50/60p auto K=1 cap active");
			if (adaptiveKCpu.roleAdaptiveReduced)
				standIns->Engage(StandInKind::RoleAdaptiveKReduced,
					adaptiveKCpu.maxExternalRefs == 0 ? "clean peak K=0 passthrough" : "shallow-dip K=1 cap");
			if (adaptiveKCpu.coverageAdaptiveCapped)
				standIns->Engage(StandInKind::CoverageAdaptiveKCapped, "active-tile coverage hysteresis K=2->1 cap");
		}

		if (!effectiveCut && adaptiveKCpu.maxExternalRefs > 0)
		{
			if (in.prevPeak.cleanPlane != nullptr && refCount < adaptiveKCpu.maxExternalRefs)
				tryAddRefSpec(in.prevPeak.cleanPlane, false, 0, 0, in.prevPeak.motion, in.prevPeak.isExactCopyOfCurrent, in.prevPeak.ResolvedCameraHomography(), nullptr, in.prevPeak.focusConfidence, in.prevPeak.frameSpan);
			if (in.nextPeak.cleanPlane != nullptr && refCount < adaptiveKCpu.maxExternalRefs)
				tryAddRefSpec(in.nextPeak.cleanPlane, false, 1, 1, in.nextPeak.motion, in.nextPeak.isExactCopyOfCurrent, in.nextPeak.ResolvedCameraHomography(), nullptr, in.nextPeak.focusConfidence, in.nextPeak.frameSpan);
			if (in.prevPeak2.cleanPlane != nullptr && refCount < adaptiveKCpu.maxExternalRefs)
			{
				const int p2Slot = pickUnusedSlot(1, 2, 0);
				tryAddRefSpec(in.prevPeak2.cleanPlane, false, p2Slot, static_cast<int>(RefRole::PrevPeak2), in.prevPeak2.motion, in.prevPeak2.isExactCopyOfCurrent, in.prevPeak2.ResolvedCameraHomography(), nullptr, in.prevPeak2.focusConfidence, in.prevPeak2.frameSpan);
			}
			const bool anchorDuplicatesPrevPeak =
				(in.prevPeak.cleanPlane != nullptr) &&
				(anchorAgeFrames_ <= 1 || MatchesAnchorSampleSig(*in.prevPeak.cleanPlane));
			const bool anchorDuplicatesPrevPeak2 =
				(in.prevPeak2.cleanPlane != nullptr) &&
				MatchesAnchorSampleSig(*in.prevPeak2.cleanPlane);
			if (cfg_.enableAnchoredCarry && hasAnchor_ && !anchorDuplicatesPrevPeak && !anchorDuplicatesPrevPeak2 &&
			    anchorCleanTex_ != nullptr && anchorW_ == w && anchorH_ == h &&
			    anchorAgeFrames_ >= 1 && anchorAgeFrames_ <= maxAnchorAge)
			{
				const int aSlot = pickUnusedSlot(2, 1, 0);
				const Homography3x3 ancCamH = (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && anchorHomography_.valid)
					? anchorHomography_
					: Homography3x3{};
				const int reqAncSpan = NormalizeFrameSpan(in.anchorFrameSpan);
				const int effAncSpan = reqAncSpan > 1 ? reqAncSpan : (anchorAgeFrames_ > 0 ? anchorAgeFrames_ : 1);
				if (tryAddRefSpec(nullptr, false, aSlot, static_cast<int>(RefRole::PrevPeak2), in.hasAnchorComposedMotion ? &in.anchorComposedMotion : nullptr, false, ancCamH, anchorCleanTex_, nullptr, effAncSpan))
				{
					anchoredCarryRefIdx = refCount - 1;
					res.anchoredCarryUsed = true;
					res.carryUsed = true;
					if (ancCamH.valid)
						res.dpbHomographyUsed = true;
					else if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && standIns != nullptr)
						standIns->Engage(StandInKind::AnchorHomographyChainAbsent, "TdV2GpuEngine anchored carry active without valid composed anchorHomography");
				}
			}
			else if (cfg_.enableCarryForward && hasCarry_ && carryW_ == w && carryH_ == h)
			{
				const int cSlot = pickUnusedSlot(2, 1, 0);
				if (tryAddRefSpec(nullptr, true, cSlot, static_cast<int>(RefRole::Carry), in.hasCarryMotion ? &in.carryMotion : nullptr, false, Homography3x3{}, nullptr, in.carryFocusConfidence, in.carryFrameSpan))
					res.carryUsed = true;
			}
		}

		const std::vector<uint8_t>* effFaceMask = (faceMaskOverride != nullptr) ? faceMaskOverride : Detail::TryGetFaceMask(in);

		res.activeRefCount = static_cast<size_t>(refCount);

		// First frame / cut frame with no references: seed ONLY carryCleanTex_ directly (0 dispatches, 0 scratch).
		// MEDIUM-1: Never overwrite carryCleanTex_ on a 3:2 pulldown repeat!
		if (refCount == 0)
		{
			if (!in.isPulldownRepeat && carryWritesAllowed)
			{
				if (!Detail::EnsureTex(gpu, carryCleanTex_, w, h, fmtR32, true, true, true, false) ||
				    !Detail::UploadPlaneR32F(gpu, carryCleanTex_, curCleanPlane))
				{
					const bool hadCarry = hasCarry_;
					ResetCarry(gpu);
					res.carryReset = res.carryReset || hadCarry;
					return failVisible("TdV2GpuEngine carry seed upload failed", StandInKind::GpuDispatchFailed);
				}
				hasCarry_ = true;
				carryW_ = w;
				carryH_ = h;
			}
			if (effFaceMask != nullptr && !effFaceMask->empty())
			{
				if (effFaceMask->size() != numCells && standIns != nullptr)
				{
					standIns->Engage(
						StandInKind::FaceMaskSizeMismatch,
						effFaceMask->size() < numCells
							? "TdV2GpuEngine faceMask undersized vs cell grid; masking trailing cells fail-closed"
							: "TdV2GpuEngine faceMask oversized vs cell grid");
				}
				for (size_t i = 0; i < numCells; ++i)
					if (i >= effFaceMask->size() || (*effFaceMask)[i] != 0u) ++res.faceMaskedCells;
				if (res.faceMaskedCells > 0 && standIns != nullptr)
					standIns->Engage(StandInKind::FaceNonRigidMask);
			}
						if (!carryWritesAllowed && in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive)
				++res.noSplitCarrySkips; // P-TD C8: anchor/bank not re-seeded without a split
			if (in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive && !in.isPulldownRepeat && carryWritesAllowed)
			{
				if (Detail::EnsureTex(gpu, anchorCleanTex_, w, h, fmtR32, true, true, true, false) &&
				    Detail::UploadPlaneR32F(gpu, anchorCleanTex_, curCleanPlane))
				{
					hasAnchor_ = true;
					anchorW_ = w;
					anchorH_ = h;
					anchorAgeFrames_ = 1;
					anchorHomography_ = AnchorHomographyAtReanchor(in.stepCameraHomography);
					anchorSourceTex_ = nullptr;
					ancBarSlot_ = 0;
					anchorPrecSlot_ = 0;
					RecordAnchorSampleSig(curCleanPlane);
					const bool r32Blittable = ((fmtR32->caps & PL_FMT_CAP_BLITTABLE) != 0);
					if (Detail::EnsureTex(gpu, anchorBarredTex_[0], res.cellsW, res.cellsH, fmtR32, true, true, true, false, r32Blittable))
						Detail::ClearTexZeroR32WithScratch(gpu, anchorBarredTex_[0], res.cellsW, res.cellsH, scratchZeroBuf_);
					if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
					    Detail::EnsureTex(gpu, anchorPrecTex_[0], res.cellsW, res.cellsH, fmtRG32, true, true, true, true))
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
			else if (in.isConfirmedPeak && isFadeActive)
			{
				res.fadeFrozenBank = true;
			}
			else if (hasAnchor_ && !in.isPulldownRepeat)
			{
				++anchorAgeFrames_;
			}
			hasLastSeq_ = true;
			lastSeq_ = in.seq;
			res.succeeded = true;
			return res;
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
			res.a2InvalidCells = numCells;
			if (a2.inputNonFinite)
				res.nonFiniteCells = numCells;
			for (size_t ci = 0; ci < numCells; ++ci)
			{
				res.tdMaps[ci] = TdMapsView::Block{};
				res.tdMaps[ci].f[TdMapsView::kLightGain] = 1.0f;
			}
			if (carryWritesAllowed)
			{
				if (!Detail::EnsureTex(gpu, carryCleanTex_, w, h, fmtR32, true, true, true, false) ||
				    !Detail::UploadPlaneR32F(gpu, carryCleanTex_, curCleanPlane))
				{
					const bool hadCarry = hasCarry_;
					ResetCarry(gpu);
					res.carryReset = res.carryReset || hadCarry;
					return failVisible("TdV2GpuEngine carry seed upload failed on invalid A2 stats", StandInKind::GpuDispatchFailed);
				}
				hasCarry_ = true;
				carryW_ = w;
				carryH_ = h;
			}
			else
			{
				++res.noSplitCarrySkips; // P-TD C8: no upstream split -> carry not seeded with grain-bearing receivedY
			}
						if (!carryWritesAllowed && in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive)
				++res.noSplitCarrySkips; // P-TD C8: anchor/bank not re-seeded without a split
			if (in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive && !in.isPulldownRepeat && carryWritesAllowed)
			{
				if (Detail::EnsureTex(gpu, anchorCleanTex_, w, h, fmtR32, true, true, true, false) &&
				    Detail::UploadPlaneR32F(gpu, anchorCleanTex_, curCleanPlane))
				{
					hasAnchor_ = true;
					anchorW_ = w;
					anchorH_ = h;
					anchorAgeFrames_ = 1;
					anchorHomography_ = AnchorHomographyAtReanchor(in.stepCameraHomography);
					anchorSourceTex_ = nullptr;
					ancBarSlot_ = 0;
					anchorPrecSlot_ = 0;
					RecordAnchorSampleSig(curCleanPlane);
					const bool r32Blittable = ((fmtR32->caps & PL_FMT_CAP_BLITTABLE) != 0);
					if (Detail::EnsureTex(gpu, anchorBarredTex_[0], res.cellsW, res.cellsH, fmtR32, true, true, true, false, r32Blittable))
						Detail::ClearTexZeroR32WithScratch(gpu, anchorBarredTex_[0], res.cellsW, res.cellsH, scratchZeroBuf_);
					if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
					    Detail::EnsureTex(gpu, anchorPrecTex_[0], res.cellsW, res.cellsH, fmtRG32, true, true, true, true))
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
			else if (in.isConfirmedPeak && isFadeActive)
			{
				res.fadeFrozenBank = true;
			}
			else if (hasAnchor_ && !in.isPulldownRepeat)
			{
				++anchorAgeFrames_;
			}
			hasLastSeq_ = true;
			lastSeq_ = in.seq;
			res.succeeded = true;
			return res;
		}

		// Upload current frame inputs (inOwnGrainTex_ eliminated: computed on GPU as recY - curClean!).
		if (!Detail::EnsureTex(gpu, inRecYTex_, w, h, fmtR32, true, false, true, false) ||
		    !Detail::UploadPlaneR32F(gpu, inRecYTex_, in.receivedY))
		{
			const bool hadCarry = hasCarry_;
			ResetCarry(gpu);
			res.carryReset = res.carryReset || hadCarry;
			return failVisible("TdV2GpuEngine receivedY upload failed", StandInKind::GpuDispatchFailed);
		}
		pl_tex curCleanTex = inRecYTex_;
		if (hasCleanSplit)
		{
			if (!Detail::EnsureTex(gpu, inCleanYTex_, w, h, fmtR32, true, false, true, false) ||
			    !Detail::UploadPlaneR32F(gpu, inCleanYTex_, curCleanPlane))
			{
				const bool hadCarry = hasCarry_;
				ResetCarry(gpu);
				res.carryReset = res.carryReset || hadCarry;
				return failVisible("TdV2GpuEngine cleanY upload failed", StandInKind::GpuDispatchFailed);
			}
			curCleanTex = inCleanYTex_;
		}

		// Optional explicit Field B CodecModel prediction P_B (M1: validate dimensions & upload to GPU).
		pl_tex codecModelPbTex = nullptr;
		if (in.codecModelPb != nullptr)
		{
			if (in.codecModelPb->Empty() || in.codecModelPb->w != w || in.codecModelPb->h != h)
			{
				const bool hadCarry = hasCarry_;
				ResetCarry(gpu);
				res.carryReset = res.carryReset || hadCarry;
				return failVisible("TdV2GpuEngine codecModelPb dimension mismatch", StandInKind::GpuDispatchFailed);
			}
			if (!Detail::EnsureTex(gpu, inCodecModelPbTex_, w, h, fmtR32, true, false, true, false) ||
			    !Detail::UploadPlaneR32F(gpu, inCodecModelPbTex_, *in.codecModelPb))
			{
				const bool hadCarry = hasCarry_;
				ResetCarry(gpu);
				res.carryReset = res.carryReset || hadCarry;
				return failVisible("TdV2GpuEngine codecModelPb upload failed", StandInKind::GpuDispatchFailed);
			}
			codecModelPbTex = inCodecModelPbTex_;
		}

		// Ensure host-readable output staging textures for ProcessFrame readback.
		if (!Detail::EnsureTex(gpu, outYTex_, w, h, fmtR32, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outCleanTex_, w, h, fmtR32, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outDeltaTex_, w, h, fmtRG32, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outTdMapsTex_, res.cellsW, 3 * res.cellsH, fmtTdMaps, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outDiagFlagsTex_, res.cellsW, res.cellsH, fmtRGBA32, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outGuardCellTex_, res.cellsW, res.cellsH, fmtRG32, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outWarpDiagTex_, res.cellsW, res.cellsH, fmtRG32, true, true, false, true))
		{
			const bool hadCarry = hasCarry_;
			ResetCarry(gpu);
			res.carryReset = res.carryReset || hadCarry;
			return failVisible("TdV2GpuEngine output texture allocation failed", StandInKind::GpuDispatchFailed);
		}

		CoreDispatchParams p{};
		p.seq = in.seq;
		p.w = w;
		p.h = h;
		p.cellsW = res.cellsW;
		p.cellsH = res.cellsH;
		p.cellPx = cellPx;
		p.grainCellPx = grainCellPx;
		p.active = active;
		p.recYTex = inRecYTex_;
		p.curCleanTex = curCleanTex;
		p.hasCleanSplit = hasCleanSplit;
		p.retainedGrainVar = &in.retainedGrainVar;
		p.cellStepScale = &in.cellStepScale;
		p.explicitFocusChangeCells = in.explicitFocusChangeCells;
		p.explicitDefocusedCells = Detail::TryGetExplicitDefocusedCells(in);
		p.faceMask = effFaceMask;
		p.fastObjectMask = in.fastObjectMask;
		p.codecModelPbTex = codecModelPbTex;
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
		p.stepCameraHomography = in.stepCameraHomography;
		p.anchoredCarryRefIdx = anchoredCarryRefIdx;
		p.hasAnchorComposedMotion = in.hasAnchorComposedMotion;
		p.anchorComposedMotion = in.hasAnchorComposedMotion ? &in.anchorComposedMotion : nullptr;
		p.hasDirectPeakToPeakMotion = in.hasDirectPeakToPeakMotion;
		p.directPeakToPeakMotion = in.hasDirectPeakToPeakMotion ? &in.directPeakToPeakMotion : nullptr;
		p.outYTex = outYTex_;
		p.outCleanTex = outCleanTex_;
		p.outDeltaTex = outDeltaTex_;
		p.outTdMapsTex = outTdMapsTex_;
		p.outDiagFlagsTex = outDiagFlagsTex_;
		p.outGuardCellTex = outGuardCellTex_;
		p.outWarpDiagTex = outWarpDiagTex_;
		p.readbackCellDiag = true;

		CoreDispatchOutcome oc{};
		if (!ExecuteGpuCore(gpu, dispatch, p, refSpecs.data(), refCount, arena, oc, standIns))
		{
			res.carryReset = res.carryReset || oc.carryReset;
			res.scratchShort = oc.scratchShort;
			res.lastError = lastError_;
			res.succeeded = false;
			return res;
		}

		res.dispatchCount = oc.dispatches;
		res.guardViolationCells = oc.guardViolationCells;
		res.guardUnreachableCells = oc.guardUnreachableCells;
		res.focusVetoCells = oc.focusVetoCells;
		res.faceMaskedCells = oc.faceMaskedCells;
		res.nonFiniteCells = oc.nonFiniteCells;
		res.singularCells = oc.singularCells;
		res.singleRefA2Cells = oc.singleRefA2Cells;
		res.borderBilinearPixels = oc.borderBilinearPixels;
		res.usedNorm16Bands = oc.usedNorm16Bands;
		res.bandRingHits = oc.bandRingHits;
		res.bandRingMisses = oc.bandRingMisses;
		res.bandRingServedRefs = oc.bandRingServedRefs;
		res.bandRingWarpFallbackRefs = oc.bandRingWarpFallbackRefs;
		res.tdMapsResidualSaturatedCells = oc.tdMapsResidualSaturatedCells;
		res.voterCarryVetoCells = oc.voterCarryVetoCells;
		res.dpbKalmanUpdatedCells = oc.dpbKalmanUpdatedCells;
		res.fadeFrozenBank = res.fadeFrozenBank || oc.fadeFrozenBank;
		res.realTimeLmOnlyActive = oc.realTimeLmOnlyActive;
		res.noSplitCarrySkips += oc.noSplitCarrySkips;
		res.noSplitFineBandUntouched = res.noSplitFineBandUntouched || oc.noSplitFineBandUntouched;
		res.fastObjectMaskedCells = oc.fastObjectMaskedCells;
		res.tdMaps = std::move(oc.tdMaps);

		// Download full-res planes (Mode::Shadow skips outYTex_ download since outputY == receivedY bit-exact!).
		bool anyBoundEngaged = false;
		if (cfg_.ModifiesPixels())
		{
			TdV2Plane gpuOutY;
			if (!Detail::DownloadPlaneR32F(gpu, outYTex_, w, h, gpuOutY))
			{
				const bool hadCarry = hasCarry_;
				ResetCarry(gpu);
				res.carryReset = res.carryReset || hadCarry;
				return failVisible("TdV2GpuEngine outputY download failed", StandInKind::GpuDispatchFailed);
			}
			res.outputY = std::move(gpuOutY);
		}
		if (!Detail::DownloadPlaneR32F(gpu, outCleanTex_, w, h, res.outputClean) ||
		    !Detail::DownloadDeltaRG32F(gpu, outDeltaTex_, w, h, res.tdDelta, anyBoundEngaged))
		{
			const bool hadCarry = hasCarry_;
			ResetCarry(gpu);
			res.carryReset = res.carryReset || hadCarry;
			return failVisible("TdV2GpuEngine outputClean/tdDelta download failed", StandInKind::GpuDispatchFailed);
		}

		if (in.isConfirmedPeak && cfg_.enableAnchoredCarry && hasAnchor_)
			RecordAnchorSampleSig(res.outputClean);

		if (anyBoundEngaged && standIns != nullptr)
			standIns->Engage(StandInKind::TransformUnknownBound);

		res.succeeded = true;
		return res;
	}

	ChromaGpuApplyResult TdV2GpuEngine::ApplyChromaDeltaGpu(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const ChromaGpuApplyInput& in,
		StandInRegistry* standIns)
	{
		ChromaGpuApplyResult res;
		auto failChroma = [&](const std::string& msg, StandInKind kind) -> ChromaGpuApplyResult
		{
			lastError_ = msg;
			res.lastError = msg;
			res.succeeded = false;
			++failures_;
			if (standIns != nullptr)
				standIns->Engage(kind, msg.c_str());
			return res;
		};

		if (!gpu || !dispatch)
			return failChroma("ApplyChromaDeltaGpu null pl_gpu or pl_dispatch", StandInKind::GpuDispatchFailed);
		if (ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);
		ownerGpu_ = gpu;
		if (in.lumaW <= 0 || in.lumaH <= 0)
			return failChroma("ApplyChromaDeltaGpu invalid luma dimensions", StandInKind::GpuDispatchFailed);
		if (!std::isfinite(in.siting.shiftX) || !std::isfinite(in.siting.shiftY))
			return failChroma("ApplyChromaDeltaGpu non-finite siting shift", StandInKind::NonFiniteClosure);

		const bool isRgb = (in.deliveredFormat == DeliveredChromaFormat::Rgb444);
		const ChromaSubsampling delivSub = DeliveredSubsampling(in.deliveredFormat);
		const int dSubX = SubsampleX(delivSub);
		const int dSubY = SubsampleY(delivSub);
		const int cSubX = SubsampleX(in.codedSubsampling);
		const int cSubY = SubsampleY(in.codedSubsampling);
		const int dW = ChromaDetail::SubsampledDim(in.lumaW, dSubX);
		const int dH = ChromaDetail::SubsampledDim(in.lumaH, dSubY);
		const int cW = ChromaDetail::SubsampledDim(in.lumaW, cSubX);
		const int cH = ChromaDetail::SubsampledDim(in.lumaH, cSubY);

		if (in.codedDeltaCb.w != cW || in.codedDeltaCb.h != cH ||
		    in.codedDeltaCr.w != cW || in.codedDeltaCr.h != cH)
		{
			return failChroma("ApplyChromaDeltaGpu codedDelta dimension mismatch", StandInKind::GpuDispatchFailed);
		}

		if (isRgb)
		{
			if (in.deliveredR.w != dW || in.deliveredR.h != dH ||
			    in.deliveredG.w != dW || in.deliveredG.h != dH ||
			    in.deliveredB.w != dW || in.deliveredB.h != dH)
			{
				return failChroma("ApplyChromaDeltaGpu RGB dimension mismatch", StandInKind::GpuDispatchFailed);
			}
			if (!std::isfinite(in.matrix.kr) || !std::isfinite(in.matrix.kg) || !std::isfinite(in.matrix.kb) ||
			    !(in.matrix.kg > kEngineNumFloor))
			{
				return failChroma("ApplyChromaDeltaGpu invalid YCbCr matrix", StandInKind::NonFiniteClosure);
			}
		}
		else
		{
			if (in.deliveredCb.w != dW || in.deliveredCb.h != dH ||
			    in.deliveredCr.w != dW || in.deliveredCr.h != dH)
			{
				return failChroma("ApplyChromaDeltaGpu YUV dimension mismatch", StandInKind::GpuDispatchFailed);
			}
		}

		const ActiveRect lumaActive = in.activeRect.Empty()
			? ActiveRect::Full(in.lumaW, in.lumaH)
			: in.activeRect.ClampedTo(in.lumaW, in.lumaH);
		const ActiveRect cActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, in.lumaW, in.lumaH, cSubX, cSubY, cW, cH);
		const ActiveRect dActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, in.lumaW, in.lumaH, dSubX, dSubY, dW, dH);
		const bool identityGrid = (in.codedSubsampling == delivSub && cW == dW && cH == dH);

		// Scan active coded delta; note !(NaN == 0.0) is true, so non-finite coded delta forces allZeroDelta = false.
		bool allZeroDelta = true;
		for (int cy = cActive.y0; cy < cActive.y1 && allZeroDelta; ++cy)
		{
			for (int cx = cActive.x0; cx < cActive.x1; ++cx)
			{
				const size_t i = static_cast<size_t>(cy) * static_cast<size_t>(cW) + static_cast<size_t>(cx);
				if (!(in.codedDeltaCb.v[i] == 0.0) || !(in.codedDeltaCr.v[i] == 0.0))
				{
					allZeroDelta = false;
					break;
				}
			}
		}

		// Speedup (7): when allZeroDelta is true, verify delivered pixels are all finite so M-NEW-1 NaN closure
		// is NEVER skipped; when finite too, return bit-exact passthrough with 0 GPU dispatches!
		if (allZeroDelta)
		{
			bool allDeliveredFinite = true;
			if (isRgb)
			{
				for (size_t i = 0; i < in.deliveredR.v.size(); ++i)
				{
					if (!std::isfinite(in.deliveredR.v[i]) ||
					    !std::isfinite(in.deliveredG.v[i]) ||
					    !std::isfinite(in.deliveredB.v[i]))
					{
						allDeliveredFinite = false;
						break;
					}
				}
			}
			else
			{
				for (size_t i = 0; i < in.deliveredCb.v.size(); ++i)
				{
					if (!std::isfinite(in.deliveredCb.v[i]) || !std::isfinite(in.deliveredCr.v[i]))
					{
						allDeliveredFinite = false;
						break;
					}
				}
			}

			if (allDeliveredFinite)
			{
				if (isRgb)
				{
					res.outR = in.deliveredR;
					res.outG = in.deliveredG;
					res.outB = in.deliveredB;
				}
				else
				{
					res.outCb = in.deliveredCb;
					res.outCr = in.deliveredCr;
				}
				res.deliveredDeltaCb = TdV2Plane(dW, dH, 0.0);
				res.deliveredDeltaCr = TdV2Plane(dW, dH, 0.0);
				res.dispatchCount = 0;
				res.succeeded = true;
				return res;
			}
		}

		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (!fmtRG32 || !fmtRGBA32)
			return failChroma("ApplyChromaDeltaGpu required FP32 formats unsupported", StandInKind::GpuDispatchFailed);

		// Reuse cached member textures (EnsureTex is a no-op when size & format match; freed in Release(gpu)).
		if (!Detail::EnsureTex(gpu, chromaCodedDeltaTex_, cW, cH, fmtRG32, true, false, true, false))
			return failChroma("ApplyChromaDeltaGpu codedDelta texture alloc failed", StandInKind::GpuDispatchFailed);

		std::vector<float> codedBuf(static_cast<size_t>(cW) * static_cast<size_t>(cH) * 2u, 0.0f);
		for (size_t i = 0; i < static_cast<size_t>(cW) * static_cast<size_t>(cH); ++i)
		{
			codedBuf[i * 2u + 0u] = static_cast<float>(in.codedDeltaCb.v[i]);
			codedBuf[i * 2u + 1u] = static_cast<float>(in.codedDeltaCr.v[i]);
		}
		if (!Detail::UploadFloats(gpu, chromaCodedDeltaTex_, codedBuf.data()))
			return failChroma("ApplyChromaDeltaGpu codedDelta upload failed", StandInKind::GpuDispatchFailed);

		// Per-frame chroma rects, siting, identity flag, and matrix passed via VpvGpu::Var float UBOs (zero recompiles!).
		const float uDShiftX = dSubX > 1 ? in.siting.shiftX : 0.0f;
		const float uDShiftY = dSubY > 1 ? in.siting.shiftY : 0.0f;
		const float uCShiftX = cSubX > 1 ? in.siting.shiftX : 0.0f;
		const float uCShiftY = cSubY > 1 ? in.siting.shiftY : 0.0f;
		const float uAllZeroDelta = allZeroDelta ? 1.0f : 0.0f;
		const float uIdentityGrid = identityGrid ? 1.0f : 0.0f;
		const float uCAx0 = static_cast<float>(cActive.x0);
		const float uCAy0 = static_cast<float>(cActive.y0);
		const float uCAx1 = static_cast<float>(cActive.x1);
		const float uCAy1 = static_cast<float>(cActive.y1);
		const float uDAx0 = static_cast<float>(dActive.x0);
		const float uDAy0 = static_cast<float>(dActive.y0);
		const float uDAx1 = static_cast<float>(dActive.x1);
		const float uDAy1 = static_cast<float>(dActive.y1);
		const float uKr = static_cast<float>(in.matrix.kr);
		const float uKg = static_cast<float>(in.matrix.kg);
		const float uKb = static_cast<float>(in.matrix.kb);

		const ChromaApplyHeaderKey caKey{ dW, dH, dSubX, dSubY, cSubX, cSubY };
		if (!chromaApplyHeaderCache_.valid || !(chromaApplyHeaderCache_.key == caKey))
		{
			chromaApplyHeaderCache_.Clear();
			chromaApplyHeaderCache_.valid = true;
			chromaApplyHeaderCache_.key = caKey;
			std::string& hStr = chromaApplyHeaderCache_.hdr;
			hStr += VpvGpu::DefineInt("TD_DW", dW);
			hStr += VpvGpu::DefineInt("TD_DH", dH);
			hStr += VpvGpu::DefineInt("TD_DSUB_X", dSubX);
			hStr += VpvGpu::DefineInt("TD_DSUB_Y", dSubY);
			hStr += VpvGpu::DefineInt("TD_CSUB_X", cSubX);
			hStr += VpvGpu::DefineInt("TD_CSUB_Y", cSubY);
			hStr += VpvGpu::Define("TD_NUM_FLOOR", kEngineNumFloor);
			hStr += Shaders::kCoreHelpers;
			hStr += Shaders::kPassChromaDeltaHeader;
		}
		const std::string& hdr = chromaApplyHeaderCache_.hdr;

		const int gx = Detail::GroupsFor(dW, 16);
		const int gy = Detail::GroupsFor(dH, 16);

		auto recordChromaStandIns = [&]()
		{
			if (standIns == nullptr)
				return;
			if (res.nonFinitePixels > 0)
				standIns->Engage(StandInKind::NonFiniteClosure, "ApplyChromaDeltaGpu GPU non-finite closure");
			if (res.borderBilinearPixels > 0)
				standIns->Engage(StandInKind::BorderBilinearFallback, "ApplyChromaDeltaGpu active border");
		};

		if (!isRgb)
		{
			bool ok = Detail::EnsureTex(gpu, chromaDelivUvTex_, dW, dH, fmtRG32, true, false, true, false) &&
			          Detail::EnsureTex(gpu, chromaOutUvTex_, dW, dH, fmtRGBA32, true, true, false, true) &&
			          Detail::EnsureTex(gpu, chromaOutDeltaTex_, dW, dH, fmtRG32, true, true, false, true);
			if (ok)
			{
				std::vector<float> uvBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 2u, 0.0f);
				for (size_t i = 0; i < in.deliveredCb.v.size(); ++i)
				{
					uvBuf[i * 2u + 0u] = static_cast<float>(in.deliveredCb.v[i]);
					uvBuf[i * 2u + 1u] = static_cast<float>(in.deliveredCr.v[i]);
				}
				ok = Detail::UploadFloats(gpu, chromaDelivUvTex_, uvBuf.data());
			}
			if (ok)
			{
				pl_shader_desc d[4] = {
					VpvGpu::Sampled("deliv_uv", chromaDelivUvTex_),
					VpvGpu::Sampled("coded_delta", chromaCodedDeltaTex_),
					VpvGpu::Storage("out_uv", chromaOutUvTex_),
					VpvGpu::Storage("out_delta", chromaOutDeltaTex_)
				};
				pl_shader_var cv[14] = {
					VpvGpu::Var("u_dshift_x", &uDShiftX),
					VpvGpu::Var("u_dshift_y", &uDShiftY),
					VpvGpu::Var("u_cshift_x", &uCShiftX),
					VpvGpu::Var("u_cshift_y", &uCShiftY),
					VpvGpu::Var("u_all_zero_delta", &uAllZeroDelta),
					VpvGpu::Var("u_identity_grid", &uIdentityGrid),
					VpvGpu::Var("u_cax0", &uCAx0),
					VpvGpu::Var("u_cay0", &uCAy0),
					VpvGpu::Var("u_cax1", &uCAx1),
					VpvGpu::Var("u_cay1", &uCAy1),
					VpvGpu::Var("u_dax0", &uDAx0),
					VpvGpu::Var("u_day0", &uDAy0),
					VpvGpu::Var("u_dax1", &uDAx1),
					VpvGpu::Var("u_day1", &uDAy1)
				};
				ok = VpvGpu::Pass(dispatch, "td_v2_chroma_apply_yuv", hdr, Shaders::kPassChromaApplyYuv,
				                  d, 4, cv, 14, gx, gy, 0, 16, 16);
				if (ok)
					res.dispatchCount = 1;
			}
			if (ok)
			{
				std::vector<float> outBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 4u, 0.0f);
				std::vector<float> delOutBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 2u, 0.0f);
				ok = Detail::DownloadFloats(gpu, chromaOutUvTex_, outBuf.data()) &&
				     Detail::DownloadFloats(gpu, chromaOutDeltaTex_, delOutBuf.data());
				if (ok)
				{
					res.outCb = TdV2Plane(dW, dH, 0.0);
					res.outCr = TdV2Plane(dW, dH, 0.0);
					res.deliveredDeltaCb = TdV2Plane(dW, dH, 0.0);
					res.deliveredDeltaCr = TdV2Plane(dW, dH, 0.0);
					for (size_t i = 0; i < res.outCb.v.size(); ++i)
					{
						res.outCb.v[i] = static_cast<double>(outBuf[i * 4u + 0u]);
						res.outCr.v[i] = static_cast<double>(outBuf[i * 4u + 1u]);
						const unsigned fl = static_cast<unsigned>(Detail::NonNegRoundToSize(outBuf[i * 4u + 2u]));
						if ((fl & 1u) != 0u) ++res.nonFinitePixels;
						if ((fl & 2u) != 0u) ++res.borderBilinearPixels;
						res.deliveredDeltaCb.v[i] = static_cast<double>(delOutBuf[i * 2u + 0u]);
						res.deliveredDeltaCr.v[i] = static_cast<double>(delOutBuf[i * 2u + 1u]);
					}
				}
			}
			if (!ok)
				return failChroma("td_v2_chroma_apply_yuv dispatch or transfer failed", StandInKind::GpuDispatchFailed);
			recordChromaStandIns();
			res.succeeded = true;
			return res;
		}

		// Unclipped RGB delivery path (cached member textures).
		bool ok = Detail::EnsureTex(gpu, chromaDelivRgbTex_, dW, dH, fmtRGBA32, true, false, true, false) &&
		          Detail::EnsureTex(gpu, chromaOutRgbTex_, dW, dH, fmtRGBA32, true, true, false, true) &&
		          Detail::EnsureTex(gpu, chromaOutDeltaTex_, dW, dH, fmtRG32, true, true, false, true);
		if (ok)
		{
			std::vector<float> rgbBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 4u, 0.0f);
			for (size_t i = 0; i < in.deliveredR.v.size(); ++i)
			{
				rgbBuf[i * 4u + 0u] = static_cast<float>(in.deliveredR.v[i]);
				rgbBuf[i * 4u + 1u] = static_cast<float>(in.deliveredG.v[i]);
				rgbBuf[i * 4u + 2u] = static_cast<float>(in.deliveredB.v[i]);
				rgbBuf[i * 4u + 3u] = 0.0f;
			}
			ok = Detail::UploadFloats(gpu, chromaDelivRgbTex_, rgbBuf.data());
		}
		if (ok)
		{
			pl_shader_desc d[4] = {
				VpvGpu::Sampled("deliv_rgb", chromaDelivRgbTex_),
				VpvGpu::Sampled("coded_delta", chromaCodedDeltaTex_),
				VpvGpu::Storage("out_rgb", chromaOutRgbTex_),
				VpvGpu::Storage("out_delta", chromaOutDeltaTex_)
			};
			pl_shader_var rv[17] = {
				VpvGpu::Var("u_dshift_x", &uDShiftX),
				VpvGpu::Var("u_dshift_y", &uDShiftY),
				VpvGpu::Var("u_cshift_x", &uCShiftX),
				VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_all_zero_delta", &uAllZeroDelta),
				VpvGpu::Var("u_identity_grid", &uIdentityGrid),
				VpvGpu::Var("u_cax0", &uCAx0),
				VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1),
				VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_dax0", &uDAx0),
				VpvGpu::Var("u_day0", &uDAy0),
				VpvGpu::Var("u_dax1", &uDAx1),
				VpvGpu::Var("u_day1", &uDAy1),
				VpvGpu::Var("u_kr", &uKr),
				VpvGpu::Var("u_kg", &uKg),
				VpvGpu::Var("u_kb", &uKb)
			};
			ok = VpvGpu::Pass(dispatch, "td_v2_chroma_apply_rgb", hdr, Shaders::kPassChromaApplyRgb,
			                  d, 4, rv, 17, gx, gy, 0, 16, 16);
			if (ok)
				res.dispatchCount = 1;
		}
		if (ok)
		{
			std::vector<float> rgbOutBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 4u, 0.0f);
			std::vector<float> delOutBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 2u, 0.0f);
			ok = Detail::DownloadFloats(gpu, chromaOutRgbTex_, rgbOutBuf.data()) &&
			     Detail::DownloadFloats(gpu, chromaOutDeltaTex_, delOutBuf.data());
			if (ok)
			{
				res.outR = TdV2Plane(dW, dH, 0.0);
				res.outG = TdV2Plane(dW, dH, 0.0);
				res.outB = TdV2Plane(dW, dH, 0.0);
				res.deliveredDeltaCb = TdV2Plane(dW, dH, 0.0);
				res.deliveredDeltaCr = TdV2Plane(dW, dH, 0.0);
				for (size_t i = 0; i < res.outR.v.size(); ++i)
				{
					res.outR.v[i] = static_cast<double>(rgbOutBuf[i * 4u + 0u]);
					res.outG.v[i] = static_cast<double>(rgbOutBuf[i * 4u + 1u]);
					res.outB.v[i] = static_cast<double>(rgbOutBuf[i * 4u + 2u]);
					const unsigned fl = static_cast<unsigned>(Detail::NonNegRoundToSize(rgbOutBuf[i * 4u + 3u]));
					if ((fl & 1u) != 0u) ++res.nonFinitePixels;
					if ((fl & 2u) != 0u) ++res.borderBilinearPixels;
					res.deliveredDeltaCb.v[i] = static_cast<double>(delOutBuf[i * 2u + 0u]);
					res.deliveredDeltaCr.v[i] = static_cast<double>(delOutBuf[i * 2u + 1u]);
				}
			}
		}
		if (!ok)
			return failChroma("td_v2_chroma_apply_rgb dispatch or transfer failed", StandInKind::GpuDispatchFailed);
		recordChromaStandIns();
		res.succeeded = true;
		return res;
	}

	bool TdV2GpuEngine::ExecuteGpuCore(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const CoreDispatchParams& p,
		const ActiveRefSpec* refSpecs,
		int refCount,
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
		CoreDispatchOutcome& oc,
		StandInRegistry* standIns)
	{
		const int w = p.w;
		const int h = p.h;
		const int cw = p.cellsW;
		const int ch = p.cellsH;
		const int wHalf = (w + 1) / 2;
		const int hHalf = (h + 1) / 2;
		const size_t numCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);
		const int K = refCount;
		const bool compactBands = Detail::UseCompactHalfLow(cfg_);

		auto resetCarryIfActive = [&]()
		{
			const bool hadCarry = hasCarry_;
			ResetCarry(gpu);
			oc.carryReset = oc.carryReset || hadCarry;
		};

		auto failCore = [&](const std::string& msg, StandInKind kind) -> bool
		{
			lastLumaFocusMapValid_ = false;
			lastError_ = msg;
			++failures_;
			if (standIns != nullptr)
				standIns->Engage(kind, msg.c_str());
			return false;
		};

		const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16);
		const pl_fmt fmtRG16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
		const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		const pl_fmt fmtTdMaps = VpSkeleton::PlTexBackend::FindFormat(gpu, kTdMapsTexFormat);
		if (!fmtR16 || !fmtR32 || !fmtRG32 || !fmtRGBA32 || !fmtTdMaps)
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine required FP32/R16/tdMaps texture formats unsupported on pl_gpu", StandInKind::GpuDispatchFailed);
		}
		const bool useNorm16Bands = compactBands && ShouldUseNorm16Bands(cfg_) && (fmtRG16 != nullptr);
		const pl_fmt fmtBandRG = useNorm16Bands ? fmtRG16 : fmtRG32;
		const VpSkeleton::TexFormat texFmtBandRG = useNorm16Bands ? VpSkeleton::TexFormat::RG16 : VpSkeleton::TexFormat::RG32F;
		oc.usedNorm16Bands = useNorm16Bands;

		// Acquire per-frame scratch via RAII ArenaScopeGuard (or private fallback ONLY when arena == nullptr).
		Detail::ArenaScopeGuard scopeGuard(arena, kArenaScope);
		ScratchSet sc{};
		if (arena != nullptr)
		{
			DestroyPrivateScratch(gpu);

			const uint32_t uw = static_cast<uint32_t>(w);
			const uint32_t uh = static_cast<uint32_t>(h);
			const uint32_t uwH = static_cast<uint32_t>(wHalf);
			const uint32_t uhH = static_cast<uint32_t>(hHalf);
			const uint32_t ucw = static_cast<uint32_t>(cw);
			const uint32_t uch = static_cast<uint32_t>(ch);

			const VpSkeleton::TexShape shFullRGBA{ uw, uh, VpSkeleton::TexFormat::RGBA32F };
			const VpSkeleton::TexShape shHalfBand{ uwH, uhH, texFmtBandRG };
			const VpSkeleton::TexShape shFullBand{ uw, uh, texFmtBandRG };
			const VpSkeleton::TexShape shFullRG{ uw, uh, VpSkeleton::TexFormat::RG32F };
			const VpSkeleton::TexShape shFullR32{ uw, uh, VpSkeleton::TexFormat::R32F };
			const VpSkeleton::TexShape shFullR16{ uw, uh, VpSkeleton::TexFormat::R16 };
			const VpSkeleton::TexShape shCell3RGBA{ 3u * ucw, uch, VpSkeleton::TexFormat::RGBA32F };
			const VpSkeleton::TexShape shCellStats{ 3u * ucw, 3u * uch, VpSkeleton::TexFormat::RGBA32F };
			const VpSkeleton::TexShape shCellRGBA{ ucw, uch, VpSkeleton::TexFormat::RGBA32F };

			bool ok = scopeGuard.opened;
			if (ok)
			{
				if (compactBands)
				{
					// H7 + SC-06: FP32 RG32F by default; optional 16-bit normalized integer RG16 in RealTime for sourceBits <= 12 (NEVER FP16!).
					sc.curBandsMH = arena->Acquire(kArenaOwner, shFullBand);
					for (int i = 0; i < kMaxGpuRefs; ++i)
						sc.refBandsMH[i] = arena->Acquire(kArenaOwner, shFullBand);
					sc.curBandsLD3 = arena->Acquire(kArenaOwner, shHalfBand);
					for (int i = 0; i < kMaxGpuRefs; ++i)
						sc.refBandsLD3[i] = arena->Acquire(kArenaOwner, shHalfBand);
					sc.bandHalfTmp = arena->Acquire(kArenaOwner, shHalfBand);
				}
				else
				{
					sc.curBands = arena->Acquire(kArenaOwner, shFullRGBA);
					for (int i = 0; i < kMaxGpuRefs; ++i)
						sc.refBands[i] = arena->Acquire(kArenaOwner, shFullRGBA);
					sc.bandTmpH = arena->Acquire(kArenaOwner, shFullRGBA);
				}
				sc.warpedVal = arena->Acquire(kArenaOwner, useNorm16Bands ? shFullR16 : shFullR32);
				sc.refFlags[0] = arena->Acquire(kArenaOwner, shFullR16);
				sc.refFlags[1] = arena->Acquire(kArenaOwner, shFullR16);
				sc.deltaScratch = arena->Acquire(kArenaOwner, shFullRG);
				sc.deltaOutScratch = useNorm16Bands ? arena->Acquire(kArenaOwner, shFullRG) : nullptr;
				sc.motionGate = arena->Acquire(kArenaOwner, shCell3RGBA);
				sc.cellWeights = arena->Acquire(kArenaOwner, shCell3RGBA);
				sc.cellDiagC = arena->Acquire(kArenaOwner, shCell3RGBA);
				sc.cellStats = arena->Acquire(kArenaOwner, shCellStats);
				sc.cellFocus = arena->Acquire(kArenaOwner, shCellRGBA);
				ok = sc.AllNonNull(compactBands) && (!useNorm16Bands || sc.deltaOutScratch != nullptr);
			}
			if (!ok)
			{
				resetCarryIfActive();
				scratchShort_ = true;
				oc.scratchShort = true;
				return failCore("GPU scratch arena shortage (frame skipped visibly)", StandInKind::GpuScratchShortage);
			}
		}
		else
		{
			// LOW-2 / Rule 4: Private scratch fallback (arena == nullptr) MUST NEVER be silent.
			if (standIns != nullptr)
				standIns->Engage(StandInKind::GpuPrivateScratchFallback, "TdV2GpuEngine arena == nullptr; using owned priv* scratch textures");
			if (!EnsurePrivateScratch(gpu, w, h, wHalf, hHalf, cw, ch, compactBands, useNorm16Bands,
			                          fmtR16, fmtR32, fmtBandRG, fmtRG32, fmtRGBA32, sc))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine private scratch texture allocation failed", StandInKind::GpuDispatchFailed);
			}
		}

		// P-TD C8/C8b (owner 12-05 O2): without an upstream split no carry/anchor/bank write happens and the fine band is untouched.
		const bool carryWritesAllowed = p.hasCleanSplit;
		const bool lmOnlyThisFrame = cfg_.realTimeLmOnly || !p.hasCleanSplit;
		const bool phaseAEarlyOut = cfg_.enablePhaseATileEarlyOut;
		const bool needCarryClean = !phaseAEarlyOut || cfg_.enableCarryForward || cfg_.enableAnchoredCarry;
		const bool needOutClean = (p.outCleanTex != nullptr) || !phaseAEarlyOut || (p.isConfirmedPeak && cfg_.enableAnchoredCarry);

		// Speedup #5: Skip allocating persistent carryCleanTex_ / outCleanTex_ in RealTime Phase-A when carry & outClean are unused (-66.4 MiB VRAM @ 4K!).
		if (needCarryClean && !Detail::EnsureTex(gpu, carryCleanTex_, w, h, fmtR32, true, true, true, false))
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine carryCleanTex_ allocation failed", StandInKind::GpuDispatchFailed);
		}

		// Resolve or lazily allocate fallback output targets (zero unnecessary allocation when caller supplies pl_tex!).
		pl_tex dstOutClean = p.outCleanTex;
		if (!dstOutClean && needOutClean)
		{
			if (!Detail::EnsureTex(gpu, outCleanTex_, w, h, fmtR32, true, true, false, p.readbackCellDiag))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine outCleanTex_ alloc failed", StandInKind::GpuDispatchFailed);
			}
			dstOutClean = outCleanTex_;
		}
		pl_tex dstOutDelta = p.outDeltaTex;
		if (!dstOutDelta)
		{
			// Zero-copy RealTime (tdDeltaTex == nullptr): reuse arena scratch instead of leaking persistent
			// outDeltaTex_ (saves 66.4 MiB persistent VRAM at 4K and honors includeRealTimeInternalOutputs == false!).
			if (compactBands && useNorm16Bands && sc.deltaOutScratch != nullptr)
			{
				dstOutDelta = sc.deltaOutScratch;
			}
			else if (compactBands && !useNorm16Bands && !p.transformIdentified8x8 && sc.deltaScratch != nullptr)
			{
				dstOutDelta = sc.deltaScratch;
			}
			else
			{
				if (!Detail::EnsureTex(gpu, outDeltaTex_, w, h, fmtRG32, true, true, false, p.readbackCellDiag))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine outDeltaTex_ alloc failed", StandInKind::GpuDispatchFailed);
				}
				dstOutDelta = outDeltaTex_;
			}
		}
		pl_tex dstTdMaps = p.outTdMapsTex;
		if (!dstTdMaps)
		{
			if (!Detail::EnsureTex(gpu, outTdMapsTex_, cw, 3 * ch, fmtTdMaps, true, true, false, p.readbackCellDiag))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine outTdMapsTex_ alloc failed", StandInKind::GpuDispatchFailed);
			}
			dstTdMaps = outTdMapsTex_;
		}
		pl_tex dstDiagFlags = p.outDiagFlagsTex;
		if (!dstDiagFlags)
		{
			if (!Detail::EnsureTex(gpu, outDiagFlagsTex_, cw, ch, fmtRGBA32, true, true, false, p.readbackCellDiag))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine outDiagFlagsTex_ alloc failed", StandInKind::GpuDispatchFailed);
			}
			dstDiagFlags = outDiagFlagsTex_;
		}
		pl_tex dstGuardCell = p.outGuardCellTex;
		if (!dstGuardCell)
		{
			if (!Detail::EnsureTex(gpu, outGuardCellTex_, cw, ch, fmtRG32, true, true, false, p.readbackCellDiag))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine outGuardCellTex_ alloc failed", StandInKind::GpuDispatchFailed);
			}
			dstGuardCell = outGuardCellTex_;
		}
		pl_tex dstWarpDiag = p.outWarpDiagTex;
		if (!dstWarpDiag)
		{
			if (!Detail::EnsureTex(gpu, outWarpDiagTex_, cw, ch, fmtRG32, true, true, false, p.readbackCellDiag))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine outWarpDiagTex_ alloc failed", StandInKind::GpuDispatchFailed);
			}
			dstWarpDiag = outWarpDiagTex_;
		}
		// In Mode::Shadow, kPass4FusedApplyGuard skips out_y store completely; bind dead sc.warpedVal if null (zero UAV aliasing).
		pl_tex dstOutY = p.outYTex;
		if (!dstOutY)
		{
			if (!cfg_.ModifiesPixels())
			{
				dstOutY = sc.warpedVal;
			}
			else
			{
				if (!Detail::EnsureTex(gpu, outYTex_, w, h, fmtR32, true, true, false, true))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine outYTex_ alloc failed", StandInKind::GpuDispatchFailed);
				}
				dstOutY = outYTex_;
			}
		}

		// Upload motion & cellPrior ONLY when caller did not supply pre-packed GPU textures.
		lastLumaFocusMapValid_ = false;
		pl_tex motionVecTex = p.motionVecTex;
		pl_tex motionMetaTex = p.motionMetaTex;
		int motionMetaFbMask = 0;
		const bool stagedMotion = (!motionVecTex || !motionMetaTex);
		if (stagedMotion)
		{
			if (!Detail::EnsureTex(gpu, inMotionVecTex_, 3 * cw, ch, fmtRGBA32, true, false, true, false) ||
			    !Detail::EnsureTex(gpu, inMotionMetaTex_, 3 * cw, ch, fmtRGBA32, true, false, true, false))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine motion staging alloc failed", StandInKind::GpuDispatchFailed);
			}
			scratchMotVecBuf_.assign(static_cast<size_t>(3 * cw) * static_cast<size_t>(ch) * 4u, 0.0f);
			scratchMotMetaBuf_.assign(static_cast<size_t>(3 * cw) * static_cast<size_t>(ch) * 4u, 0.0f);
			for (int k = 0; k < K; ++k)
			{
				const CellMotionField& mf = *refSpecs[static_cast<size_t>(k)].motion;
				// H5: pack each reference into its FIXED motion slot (0=prevPeak, 1=nextPeak, 2=carry)
				// matching prepacked GPU motion layout identically!
				const int slot = (std::max)(0, (std::min)(2, refSpecs[static_cast<size_t>(k)].motionSlot));
				const bool hasConf = !mf.confidence.empty();
				const bool hasFb = !mf.fbErrorPx.empty();
				if (hasFb)
					motionMetaFbMask |= (1 << slot);
				for (int cy = 0; cy < ch; ++cy)
				{
					for (int cx = 0; cx < cw; ++cx)
					{
						const size_t srcIdx = static_cast<size_t>(cy) * cw + cx;
						const size_t dstTexel = static_cast<size_t>(cy) * (3 * cw) + static_cast<size_t>(slot * cw + cx);
						scratchMotVecBuf_[dstTexel * 4u + 0u] = static_cast<float>(mf.vx[srcIdx]);
						scratchMotVecBuf_[dstTexel * 4u + 1u] = static_cast<float>(mf.vy[srcIdx]);
						scratchMotVecBuf_[dstTexel * 4u + 2u] = static_cast<float>(mf.camVx[srcIdx]);
						scratchMotVecBuf_[dstTexel * 4u + 3u] = static_cast<float>(mf.camVy[srcIdx]);
						scratchMotMetaBuf_[dstTexel * 4u + 0u] = static_cast<float>(static_cast<int>(mf.cls[srcIdx]));
						scratchMotMetaBuf_[dstTexel * 4u + 1u] = mf.valid[srcIdx] ? 1.0f : 0.0f;
						scratchMotMetaBuf_[dstTexel * 4u + 2u] = hasConf ? static_cast<float>(mf.confidence[srcIdx]) : 1.0f;
						scratchMotMetaBuf_[dstTexel * 4u + 3u] = hasFb ? static_cast<float>(mf.fbErrorPx[srcIdx]) : 0.0f;
					}
				}
			}
			if (!Detail::UploadFloats(gpu, inMotionVecTex_, scratchMotVecBuf_.data()) ||
			    !Detail::UploadFloats(gpu, inMotionMetaTex_, scratchMotMetaBuf_.data()))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine motion upload failed", StandInKind::GpuDispatchFailed);
			}
			motionVecTex = inMotionVecTex_;
			motionMetaTex = inMotionMetaTex_;
		}
		// Preserve full backwards compatibility when callers supply legacy 2-channel RG32F motionMetaTex (.z=1.0, .w=0.0).
		const bool motionMetaHasConf = (motionMetaTex->params.format != nullptr && motionMetaTex->params.format->num_components >= 3);
		const bool motionMetaHasFb = (motionMetaTex->params.format != nullptr && motionMetaTex->params.format->num_components >= 4);
		if (!stagedMotion)
			motionMetaFbMask = motionMetaHasFb ? static_cast<int>(p.motionMetaFbSlotMask & 0x7u) : 0;
		const float uMotionMetaHasConf = motionMetaHasConf ? 1.0f : 0.0f;
		const float uMotionMetaHasFb = static_cast<float>(motionMetaFbMask);
		const float uEnableHardFbGate = cfg_.enableHardFbOcclusionGate ? 1.0f : 0.0f;
		const float uEnableSmoothWarp = cfg_.enableSmoothWarpVectors ? 1.0f : 0.0f;

		pl_tex cellPriorTex = p.cellPriorTex;
		if (!cellPriorTex)
		{
			if (!Detail::EnsureTex(gpu, inCellPriorTex_, cw, ch, fmtRGBA32, true, false, true, false))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine cellPrior staging alloc failed", StandInKind::GpuDispatchFailed);
			}
			const int gW = (w + p.grainCellPx - 1) / p.grainCellPx;
			scratchFloatBuf_.resize(numCells * 4u);
			bool grainPriorOutOfRange = false;
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					const size_t cIdx = static_cast<size_t>(cy) * cw + cx;
					float gv = 0.0f;
					if (p.retainedGrainVar != nullptr && !p.retainedGrainVar->empty())
					{
						const int gcx = MapCellToGrainGrid(cx, p.cellPx, p.grainCellPx);
						const int gcy = MapCellToGrainGrid(cy, p.cellPx, p.grainCellPx);
						const size_t gIdx = static_cast<size_t>(gcy) * static_cast<size_t>(gW) + static_cast<size_t>(gcx);
						if (gIdx < p.retainedGrainVar->size())
							gv = static_cast<float>((*p.retainedGrainVar)[gIdx]);
						else
							grainPriorOutOfRange = true;
					}
					float expFc = 0.0f;
					if (p.explicitFocusChangeCells != nullptr && cIdx < p.explicitFocusChangeCells->size() &&
					    (*p.explicitFocusChangeCells)[cIdx] != 0u)
					{
						expFc += 1.0f;
					}
					if (p.explicitDefocusedCells != nullptr && cIdx < p.explicitDefocusedCells->size() &&
					    (*p.explicitDefocusedCells)[cIdx] != 0u)
					{
						expFc += 2.0f;
					}
					float stepScale = 1.0f;
					if (p.cellStepScale != nullptr && cIdx < p.cellStepScale->size())
						stepScale = static_cast<float>((*p.cellStepScale)[cIdx]);
					scratchFloatBuf_[cIdx * 4u + 0u] = gv;
					scratchFloatBuf_[cIdx * 4u + 1u] = expFc;
					scratchFloatBuf_[cIdx * 4u + 2u] = stepScale;
					scratchFloatBuf_[cIdx * 4u + 3u] = 0.0f;
				}
			}
			if (grainPriorOutOfRange && standIns != nullptr)
				standIns->Engage(StandInKind::GrainPriorOutOfRange, "TdV2GpuEngine retainedGrainVar undersized for cell grid");
			if (!Detail::UploadFloats(gpu, inCellPriorTex_, scratchFloatBuf_.data()))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine cell prior upload failed", StandInKind::GpuDispatchFailed);
			}
			cellPriorTex = inCellPriorTex_;
		}
		// Preserve full backwards compatibility when callers supply legacy 2-channel RG32F cellPriorTex (.z defaults to 1.0).
		const bool cellPriorHasStepScale = (cellPriorTex->params.format != nullptr && cellPriorTex->params.format->num_components >= 3);
		const float uCellPriorHasStepScale = cellPriorHasStepScale ? 1.0f : 0.0f;

		// H13: Optional Pass-1 face / non-rigid mask texture (zero upload when absent).
		// Reject dimension-mismatched explicit faceMaskTex visibly (never sample OOB);
		// engage FaceMaskSizeMismatch when CPU faceMask size mismatches numCells (masking trailing cells fail-closed when undersized).
		pl_tex faceMaskTex = p.faceMaskTex;
		if (faceMaskTex != nullptr && (faceMaskTex->params.w != cw || faceMaskTex->params.h != ch))
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine faceMaskTex dimension mismatch (expected cellsW x cellsH)", StandInKind::FaceMaskSizeMismatch);
		}
		bool hasFaceMask = (faceMaskTex != nullptr);
		size_t cpuFaceMaskedCount = 0;
		if (!hasFaceMask && p.faceMask != nullptr && !p.faceMask->empty())
		{
			if (p.faceMask->size() != numCells && standIns != nullptr)
			{
				standIns->Engage(
					StandInKind::FaceMaskSizeMismatch,
					p.faceMask->size() < numCells
						? "TdV2GpuEngine faceMask undersized vs cell grid; masking trailing cells fail-closed"
						: "TdV2GpuEngine faceMask oversized vs cell grid");
			}
			scratchFloatBuf_.assign(numCells, 0.0f);
			for (size_t i = 0; i < numCells; ++i)
			{
				if (i >= p.faceMask->size() || (*p.faceMask)[i] != 0u)
				{
					scratchFloatBuf_[i] = 1.0f;
					++cpuFaceMaskedCount;
				}
			}
			if (cpuFaceMaskedCount > 0)
			{
				if (!Detail::EnsureTex(gpu, inFaceMaskTex_, cw, ch, fmtR32, true, false, true, false) ||
				    !Detail::UploadFloats(gpu, inFaceMaskTex_, scratchFloatBuf_.data()))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine faceMask upload failed", StandInKind::GpuDispatchFailed);
				}
				faceMaskTex = inFaceMaskTex_;
				hasFaceMask = true;
			}
		}
		const float uHasFaceMask = hasFaceMask ? 1.0f : 0.0f;
		pl_tex faceMaskBind = hasFaceMask ? faceMaskTex : sc.cellDiagC; // Distinct dummy SRV when unused

		// Pass 4 (Fix 2): Optional per-cell fast-object veto mask (zero upload when absent).
		pl_tex fastObjMaskTex = p.fastObjectMaskTex;
		if (fastObjMaskTex != nullptr && (fastObjMaskTex->params.w != cw || fastObjMaskTex->params.h != ch))
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine fastObjectMaskTex dimension mismatch (expected cellsW x cellsH)", StandInKind::NonFiniteClosure);
		}
		bool hasFastObjMask = (fastObjMaskTex != nullptr);
		size_t cpuFastObjCount = 0;
		if (!hasFastObjMask && p.fastObjectMask != nullptr && !p.fastObjectMask->empty())
		{
			scratchFloatBuf_.assign(numCells, 0.0f);
			const size_t fomN = (std::min)(numCells, p.fastObjectMask->size());
			for (size_t i = 0; i < fomN; ++i)
			{
				if ((*p.fastObjectMask)[i] != 0u)
				{
					scratchFloatBuf_[i] = 1.0f;
					++cpuFastObjCount;
				}
			}
			if (cpuFastObjCount > 0)
			{
				if (!Detail::EnsureTex(gpu, inFastObjectMaskTex_, cw, ch, fmtR32, true, false, true, false) ||
				    !Detail::UploadFloats(gpu, inFastObjectMaskTex_, scratchFloatBuf_.data()))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine fastObjectMask upload failed", StandInKind::GpuDispatchFailed);
				}
				fastObjMaskTex = inFastObjectMaskTex_;
				hasFastObjMask = true;
			}
		}
		oc.fastObjectMaskedCells = cpuFastObjCount;
		if ((cpuFastObjCount > 0 || p.fastObjectMaskTex != nullptr) && standIns != nullptr)
			standIns->Engage(StandInKind::FastObjectMaskActive, "TdV2GpuEngine fast-object mask hard-zeroed moving subject cells");
		const float uHasFastObjMask = hasFastObjMask ? 1.0f : 0.0f;
		const float uEnableTrajDilation = cfg_.enableTrajectoryMotionDilation ? 1.0f : 0.0f;
		const float uSkipFineInBokeh = BokehFineRuleActive(cfg_) ? 1.0f : 0.0f;
		const float uRealTimeLmOnly = lmOnlyThisFrame ? 1.0f : 0.0f;
		oc.realTimeLmOnlyActive = lmOnlyThisFrame;
		oc.noSplitFineBandUntouched = !p.hasCleanSplit;
		if (cfg_.realTimeLmOnly && standIns != nullptr)
			standIns->Engage(StandInKind::RealTimeLmOnlyActive, "TdV2GpuEngine RealTime L+M-only tier active (H-band untouched)");

		if (!Detail::EnsureTex(gpu, cellRefBandEnergyTex_, 2 * cw, ch, fmtRGBA32, true, true, false, false) ||
		    !Detail::EnsureTex(gpu, bandRingFiniteTex_, kBandRingSlots, 1, fmtR32, true, true, true, false) ||
		    !EnsureDummySampledTex(gpu, fmtRGBA32))
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine cellRefBandEnergyTex/bandRingFiniteTex/dummySampledTex alloc failed", StandInKind::GpuDispatchFailed);
		}

		// Stage A4-1: Optional shared per-region inputs (P11 focus confidence, P12 texture density, kEdgeMap).
		// Strictly lazy-allocated ONLY when an A4-1 toggle is ON and caller supplies CPU fallback vectors (0 VRAM when OFF!).
		const double effBokehMatchDelta = ClampBokehMatchDelta(cfg_.bokehMatchDelta);
		const bool anyRegionFeature = cfg_.enableRegionTailoring || (effBokehMatchDelta > 0.0) || cfg_.enableRegionDeband;
		const float uEnableRegionTailoring = cfg_.enableRegionTailoring ? 1.0f : 0.0f;
		const float uBokehMatchDelta = static_cast<float>(effBokehMatchDelta);
		const float uEnableRegionDeband = cfg_.enableRegionDeband ? 1.0f : 0.0f;
		const float uHasStepPrior = p.hasStepPrior ? 1.0f : 0.0f;
		pl_tex regionFocusTex = p.regionFocusTex;
		pl_tex regionPriorsTex = p.regionPriorsTex;
		pl_tex edgeMapTex = p.edgeMapTex;
		bool hasRegionFocus = (regionFocusTex != nullptr);
		bool hasRegionPriors = (regionPriorsTex != nullptr);
		bool hasEdgeMapPlane = (edgeMapTex != nullptr);
		bool hasEdgeMapCells = hasRegionPriors;
		if (anyRegionFeature)
		{
			// M1: Lazily allocate cellRegionAuxTex_ ONLY when A4-1 features are active (0 scratch VRAM when default OFF!).
			if (!Detail::EnsureTex(gpu, cellRegionAuxTex_, 2 * cw, ch, fmtRGBA32, true, true, false, false))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine cellRegionAuxTex_ allocation failed", StandInKind::GpuDispatchFailed);
			}
		}
		if (anyRegionFeature || BokehFineRuleActive(cfg_))
		{
			bool anyCpuRefFocus = false;
			if (anyRegionFeature)
			{
				for (int k = 0; k < K; ++k)
					if (refSpecs[static_cast<size_t>(k)].focusConfidence != nullptr && !refSpecs[static_cast<size_t>(k)].focusConfidence->empty())
						anyCpuRefFocus = true;
			}
			if (!hasRegionFocus && ((p.p11FocusConfidence != nullptr && !p.p11FocusConfidence->empty()) || anyCpuRefFocus))
			{
				if (!Detail::EnsureTex(gpu, inRegionFocusTex_, cw, ch, fmtRGBA32, true, false, true, false))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine regionFocus staging alloc failed", StandInKind::GpuDispatchFailed);
				}
				scratchFloatBuf_.assign(numCells * 4u, -1.0f);
				for (size_t ci = 0; ci < numCells; ++ci)
				{
					if (p.p11FocusConfidence != nullptr && ci < p.p11FocusConfidence->size())
						scratchFloatBuf_[ci * 4u + 0u] = static_cast<float>((*p.p11FocusConfidence)[ci]);
					if (anyRegionFeature)
					{
						for (int k = 0; k < K; ++k)
						{
							const auto* fv = refSpecs[static_cast<size_t>(k)].focusConfidence;
							if (fv != nullptr && ci < fv->size())
								scratchFloatBuf_[ci * 4u + static_cast<size_t>(1 + k)] = static_cast<float>((*fv)[ci]);
						}
					}
				}
				if (!Detail::UploadFloats(gpu, inRegionFocusTex_, scratchFloatBuf_.data()))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine regionFocus upload failed", StandInKind::GpuDispatchFailed);
				}
				regionFocusTex = inRegionFocusTex_;
				hasRegionFocus = true;
			}
		}
		if (anyRegionFeature)
		{
			const bool hasCpuP12 = (p.p12TextureDensity != nullptr && !p.p12TextureDensity->empty());
			const bool hasCpuEdgeC = (p.edgeMapCells != nullptr && !p.edgeMapCells->empty());
			if (!hasRegionPriors && (hasCpuP12 || hasCpuEdgeC))
			{
				if (!Detail::EnsureTex(gpu, inRegionPriorsTex_, cw, ch, fmtRGBA32, true, false, true, false))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine regionPriors staging alloc failed", StandInKind::GpuDispatchFailed);
				}
				scratchFloatBuf_.assign(numCells * 4u, -1.0f);
				for (size_t ci = 0; ci < numCells; ++ci)
				{
					if (hasCpuP12 && ci < p.p12TextureDensity->size())
						scratchFloatBuf_[ci * 4u + 0u] = static_cast<float>((*p.p12TextureDensity)[ci]);
					if (hasCpuEdgeC && ci < p.edgeMapCells->size())
						scratchFloatBuf_[ci * 4u + 1u] = static_cast<float>((*p.edgeMapCells)[ci]);
				}
				if (!Detail::UploadFloats(gpu, inRegionPriorsTex_, scratchFloatBuf_.data()))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine regionPriors upload failed", StandInKind::GpuDispatchFailed);
				}
				regionPriorsTex = inRegionPriorsTex_;
				hasRegionPriors = true;
				hasEdgeMapCells = hasCpuEdgeC;
			}
			if (!hasEdgeMapPlane && p.edgeMapPlane != nullptr && !p.edgeMapPlane->Empty() &&
			    p.edgeMapPlane->w == w && p.edgeMapPlane->h == h)
			{
				if (!Detail::EnsureTex(gpu, inEdgeMapTex_, w, h, fmtR32, true, false, true, false) ||
				    !Detail::UploadPlaneR32F(gpu, inEdgeMapTex_, *p.edgeMapPlane))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine edgeMap upload failed", StandInKind::GpuDispatchFailed);
				}
				edgeMapTex = inEdgeMapTex_;
				hasEdgeMapPlane = true;
			}
			if (standIns != nullptr)
			{
				const bool missingP11 = !hasRegionFocus;
				const bool missingP12 = (p.regionPriorsTex == nullptr && (p.p12TextureDensity == nullptr || p.p12TextureDensity->size() < numCells));
				// H3: Stage 2B uses cell-level edgeMapCells/regionPriorsTex; report RegionMapsDerived honestly when absent.
				const bool missingEdge = (p.regionPriorsTex == nullptr && (p.edgeMapCells == nullptr || p.edgeMapCells->size() < numCells));
				if (missingP11 || ((cfg_.enableRegionTailoring || cfg_.enableRegionDeband) && (missingP12 || missingEdge)))
					standIns->Engage(StandInKind::RegionMapsDerived, "TdV2GpuEngine deriving missing P11/P12/kEdgeMap from clean bands");
			}
		}
		const float uHasRegionFocus = hasRegionFocus ? 1.0f : 0.0f;
		const float uHasRegionPriors = hasRegionPriors ? 1.0f : 0.0f;
		const float uHasEdgeMapPlane = hasEdgeMapPlane ? 1.0f : 0.0f;
		const float uHasEdgeMapCells = hasEdgeMapCells ? 1.0f : 0.0f;

		// Derived physics & pre-validated coding step prior (resolved upfront in ProcessFrame / ProcessFrameGpu).
		const LumaStaticPhysics& phys = GetLumaStaticPhysics();
		const double effTopSigma = ClampHBandTopSigma(cfg_.hBandTopSigma);
		const double effStepDelta = p.a2.effStepDelta;
		const double effPhi = p.a2.effPhi;
		const bool validPhi = std::isfinite(effPhi) && effPhi > 0.0 && effPhi < 1.0;
		const RoundingCellStats& a2Stats = p.a2.stats;
		const BandWhiteNoiseGains gains = (effTopSigma > 0.0) ? ComputeBandWhiteNoiseGains(effTopSigma) : phys.gains;
		const double gainMD3 = phys.gainMD3;
		const double depthScale = DepthScale(cfg_.sourceBits);
		const double baseQuantVar = (depthScale * depthScale) / 12.0;
		const double stepNoiseVar = a2Stats.valid ? (std::max)(0.0, a2Stats.totalVar) : 0.0;
		const double effNoiseVar = (std::max)(baseQuantVar, stepNoiseVar);
		const double structureFloor = 2.0 * gainMD3 * effNoiseVar;
		const double fSharp = phys.fSharp;
		const double fDefocus = phys.fDefocus;
		const double fShiftDelta = phys.fShiftDelta;
		const double hmPeakF = phys.hmPeakF;
		const double a2PeakMidSq = phys.a2PeakMidSq;

		// Active rect & half-res active rect UBOs (zero recompiles on aspect-ratio/bar changes!).
		const ActiveRect& ar = p.active;
		const int hax0 = (std::max)(0, (std::min)(wHalf, ar.x0 / 2));
		const int hay0 = (std::max)(0, (std::min)(hHalf, ar.y0 / 2));
		const int hax1 = (std::max)(hax0, (std::min)(wHalf, (ar.x1 + 1) / 2));
		const int hay1 = (std::max)(hay0, (std::min)(hHalf, (ar.y1 + 1) / 2));

		const int bxStart = ((ar.x0 + 7) / 8) * 8;
		const int byStart = ((ar.y0 + 7) / 8) * 8;
		const int bxEnd = (ar.x1 / 8) * 8;
		const int byEnd = (ar.y1 / 8) * 8;
		// TD-U3 (H-1): 8x8 DCT STRICT/CELL POCS runs ONLY when a real encoder prediction `codecModelPbTex` is supplied;
		// the warped-peak substitute refs[0].clean is removed and absent P_B falls back visibly to the statistical limit.
		const bool hasExplicitPb = (p.codecModelPbTex != nullptr);
		const bool runDctPocs = p.transformIdentified8x8 && hasExplicitPb && (effStepDelta > 0.0) && (bxStart < bxEnd) && (byStart < byEnd);
		if (p.transformIdentified8x8 && !hasExplicitPb && standIns != nullptr)
			standIns->Engage(StandInKind::CodecModelPbStandIn, "TdV2GpuEngine Field B P_B absent; falling back to statistical limit (no warped-peak substitute)");
		const double maxAllowedStepScale = cfg_.enableAqStepScaling ? kCellStepScaleMax : 1.0;

		const float uK = static_cast<float>(K);
		const float uAx0 = static_cast<float>(ar.x0);
		const float uAy0 = static_cast<float>(ar.y0);
		const float uAx1 = static_cast<float>(ar.x1);
		const float uAy1 = static_cast<float>(ar.y1);
		const float uHAx0 = static_cast<float>(hax0);
		const float uHAy0 = static_cast<float>(hay0);
		const float uHAx1 = static_cast<float>(hax1);
		const float uHAy1 = static_cast<float>(hay1);
		const float uBx0 = static_cast<float>(bxStart);
		const float uBy0 = static_cast<float>(byStart);
		const float uBx1 = static_cast<float>(bxEnd);
		const float uBy1 = static_cast<float>(byEnd);
		const float uXform8x8 = runDctPocs ? 1.0f : 0.0f;
		const float uPixelBoundKappa = static_cast<float>(ClampPixelBoundKappa(cfg_.pixelBoundKappa));
		const float uEnableJointBound = cfg_.enableJointCrossBandBound ? 1.0f : 0.0f;
		const float uUseEmpiricalU = (cfg_.enableA2eEmpiricalPrior && !p.transformIdentified8x8) ? 1.0f : 0.0f;
		const float uUseA2ePrior = (cfg_.enableA2eEmpiricalPrior && !p.transformIdentified8x8 && !p.hasStepPrior) ? 1.0f : 0.0f;
		const float uPocsIters = static_cast<float>((std::max)(1, (std::min)(2, cfg_.cellProjIterations)));
		const float uResidualMode = (cfg_.residualMode == ResidualMode::Strict) ? 1.0f : 0.0f;
		const float uPoolRL = static_cast<float>(cfg_.PoolRadiusForBand(0));
		const float uPoolRM = static_cast<float>(cfg_.PoolRadiusForBand(1));
		const float uPoolRH = static_cast<float>(cfg_.PoolRadiusForBand(2));
		const float uEnableEbShrink = cfg_.enableEmpiricalBayesShrinkage ? 1.0f : 0.0f;
		const float uActivityTexFloor = static_cast<float>(2.0 * (gains.mid + gains.fine) * baseQuantVar);
		const float uEstimator = static_cast<float>(static_cast<int>(cfg_.estimator));
		const float uRefMotionSlot0 = (K > 0) ? static_cast<float>(refSpecs[0].motionSlot) : 0.0f;
		const float uRefMotionSlot1 = (K > 1) ? static_cast<float>(refSpecs[1].motionSlot) : 0.0f;
		const float uRefMotionSlot2 = (K > 2) ? static_cast<float>(refSpecs[2].motionSlot) : 2.0f;
		const float uRefRole0 = (K > 0) ? static_cast<float>(refSpecs[0].refRole) : 0.0f;
		const float uRefRole1 = (K > 1) ? static_cast<float>(refSpecs[1].refRole) : 1.0f;
		const float uRefRole2 = (K > 2) ? static_cast<float>(refSpecs[2].refRole) : 2.0f;
		const float uExactCopy0 = (K > 0 && refSpecs[0].isExactCopy) ? 1.0f : 0.0f;
		const float uExactCopy1 = (K > 1 && refSpecs[1].isExactCopy) ? 1.0f : 0.0f;
		const float uExactCopy2 = (K > 2 && refSpecs[2].isExactCopy) ? 1.0f : 0.0f;
		const float uHasCleanSplit = p.hasCleanSplit ? 1.0f : 0.0f;
		const float uShadowMode = cfg_.ModifiesPixels() ? 0.0f : 1.0f;
		const float uBokehMode = (cfg_.bokehMode == BokehMode::LowMidCellOnly)
			? 2.0f
			: ((cfg_.bokehMode == BokehMode::LowBandCellOnly) ? 1.0f : 0.0f);
		const float uEnableHuber = cfg_.enablePerCornerHuber ? 1.0f : 0.0f;
		const float uEnableSubpixelHDebias = cfg_.enableSubpixelHAttenuationDebias ? 1.0f : 0.0f;
		const float uEnableEdgeAwareUpsample = cfg_.enableEdgeAwareWeightUpsample ? 1.0f : 0.0f;
		const float uEnableNbrSoftClamp = cfg_.enableNeighborhoodSoftClamp ? 1.0f : 0.0f;
		const float uPsdLow = static_cast<float>(p.psdShape.bandShareLow);
		const float uPsdMid = static_cast<float>(p.psdShape.bandShareMid);
		const float uPsdFine = static_cast<float>(p.psdShape.bandShareFine);
		const float uFadeKeep = static_cast<float>(p.fadeKeep);
		const float uStepNoiseVar = static_cast<float>(stepNoiseVar > 0.0 ? effNoiseVar : 0.0);
		const float uStructureFloor = static_cast<float>(structureFloor);
		const float uA2Valid = a2Stats.valid ? 1.0f : 0.0f;
		const float uA2SigmaSent = a2Stats.valid ? static_cast<float>(a2Stats.sigmaSentSq) : 0.0f;
		const float uA2SigmaZero = a2Stats.valid ? static_cast<float>(a2Stats.sigmaZeroSq) : 0.0f;
		const float uA2TotalVar = a2Stats.valid ? static_cast<float>(a2Stats.totalVar) : 0.0f;
		const float uStepDelta = static_cast<float>(effStepDelta);
		const float uDeadZonePhi = validPhi ? static_cast<float>(effPhi) : -1.0f;
		const float uPeakCode = static_cast<float>(PeakCodeForBits(cfg_.sourceBits));

		const bool checkerboardStats = cfg_.enableCheckerboardCellStats;
		const bool bilinearWarp = (cfg_.preset == Preset::RealTime) && cfg_.enableBilinearHardwareWarp;
		const bool needLumaStats = (cfg_.enableEdgeAwareWeightUpsample || cfg_.enableRegionTailoring || cfg_.enableRegionDeband);
		const bool hasExtFocus = (!anyRegionFeature && hasRegionFocus);
		const bool wantExportFocusMap = cfg_.enableFocusMapBokehGate || (p.outLumaFocusMapTex != nullptr);
		pl_tex dstLumaFocusMap = p.outLumaFocusMapTex;
		if (wantExportFocusMap && !dstLumaFocusMap)
		{
			if (!Detail::EnsureTex(gpu, outLumaFocusMapTex_, cw, ch, fmtRGBA32, true, true, false, false))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine outLumaFocusMapTex_ allocation failed", StandInKind::GpuDispatchFailed);
			}
			dstLumaFocusMap = outLumaFocusMapTex_;
		}
		const CoreHeaderKey coreHdrKey{
			w, h, cw, ch, p.cellPx, cfg_.sourceBits,
			compactBands, useNorm16Bands, phaseAEarlyOut, bilinearWarp, checkerboardStats,
			cfg_.enableAqStepScaling, needLumaStats, anyRegionFeature, hasExtFocus,
			cfg_.enableActiveCornerHuberRenorm, cfg_.enableFocusMapBokehGate, wantExportFocusMap,
			effTopSigma
		};
		if (!coreHeaderCache_.valid || !(coreHeaderCache_.key == coreHdrKey))
		{
			coreHeaderCache_.Clear();
			coreHeaderCache_.valid = true;
			coreHeaderCache_.key = coreHdrKey;
			coreHeaderCache_.staticGeom = Detail::StaticGeomDefines(w, h, cw, ch, p.cellPx);
			if (useNorm16Bands)
			{
				coreHeaderCache_.norm16Defines += VpvGpu::DefineInt("TD_BAND_NORM16", 1);
				coreHeaderCache_.norm16Defines += VpvGpu::Define("TD_NORM16_PEAK", PeakCodeForBits(cfg_.sourceBits));
			}
			if (phaseAEarlyOut)
				coreHeaderCache_.phaseADefine = VpvGpu::DefineInt("TD_PHASE_A_EARLY_OUT", 1);
		}
		const std::string& staticGeom = coreHeaderCache_.staticGeom;
		const std::string& norm16Defines = coreHeaderCache_.norm16Defines;
		const std::string& phaseADefine = coreHeaderCache_.phaseADefine;
		const int rFine = phys.rFine;
		const int rLow = phys.rLow;
		const int rHLow = phys.rHLow;

		if (renderKeyArmed_)
			paramSsboPool_.BeginRenderFrame(armedRenderKey_);
		else
			paramSsboPool_.BeginFrame();
		int dispatches = 0;
		auto runPass = [&](const char* desc, const std::string& hdr, const char* body,
		                   const pl_shader_desc* descs, int nDescs,
		                   const pl_shader_var* vars, int nVars,
		                   int gx, int gy, int gw = 16, int gh = 16, size_t shmem = 0) -> bool
		{
			if (!VpvGpu::PassWithParamSsboOverflow(gpu, dispatch, paramSsboPool_, desc, hdr, body, descs, nDescs, vars, nVars, gx, gy, shmem, gw, gh))
				return false;
			++dispatches;
			return true;
		};

		// Zero-image-change direct export safety check for caller-supplied luma export targets (3*cw x ch RGBA32F).
		auto isSafeDirectExportTarget = [&](pl_tex target) -> bool
		{
			if (!target || target->params.w != 3 * cw || target->params.h != ch ||
			    !target->params.sampleable || !target->params.storable || target->params.format != fmtRGBA32)
				return false;
			const pl_tex forbidden[] = {
				p.recYTex, p.curCleanTex, p.codecModelPbTex, p.curLowBandTex,
				motionVecTex, motionMetaTex, cellPriorTex, faceMaskTex, fastObjMaskTex,
				regionFocusTex, regionPriorsTex, edgeMapTex,
				carryCleanTex_, anchorCleanTex_, cellDriftTex_, cellRegionAuxTex_, cellRefBandEnergyTex_,
				dstOutY, dstOutClean, dstOutDelta, dstTdMaps, dstDiagFlags, dstGuardCell, dstWarpDiag,
				sc.motionGate, sc.cellWeights, sc.cellDiagC, sc.cellStats, sc.cellFocus,
				sc.warpedVal, sc.refFlags[0], sc.refFlags[1], sc.deltaScratch, sc.deltaOutScratch,
				sc.curBands, sc.bandTmpH, sc.curBandsMH, sc.curBandsLD3, sc.bandHalfTmp
			};
			for (pl_tex f : forbidden)
				if (f != nullptr && f == target)
					return false;
			for (int k = 0; k < K; ++k)
				if (refSpecs[static_cast<size_t>(k)].gpuCleanTex == target)
					return false;
			return true;
		};

		const int fullGx = Detail::GroupsFor(w, 16);
		const int fullGy = Detail::GroupsFor(h, 16);
		const int halfGx = Detail::GroupsFor(wHalf, 16);
		const int halfGy = Detail::GroupsFor(hHalf, 16);
		const int cellGx8 = Detail::GroupsFor(cw, 8);
		const int cellGy8 = Detail::GroupsFor(ch, 8);

		// ---- PASS 1A: Camera-Relative Motion Gate + C^1 Trajectory Silhouette Dilation + C^1 FB Occlusion Gate (Pass 4) ----
		pl_tex activeMotionGate = sc.motionGate;
		{
			const bool wantExportMg = (cfg_.chromaReuseLumaWeights && cfg_.enableLeanChromaLumaReuse) || p.outLumaMotionGateTex != nullptr;
			pl_tex dstMg = p.outLumaMotionGateTex;
			if (wantExportMg && !dstMg && Detail::EnsureTex(gpu, outLumaMotionGateTex_, 3 * cw, ch, fmtRGBA32, true, true, false, false))
				dstMg = outLumaMotionGateTex_;
			const bool directMg = wantExportMg && isSafeDirectExportTarget(dstMg) &&
			                      dstMg != p.outLumaCellWeightsTex &&
			                      dstMg != p.outLumaCellDiagCTex;
			if (directMg)
				activeMotionGate = dstMg;

			const float uFrameSpan0 = static_cast<float>((K > 0) ? NormalizeFrameSpan(refSpecs[0].frameSpan) : 1);
			const float uFrameSpan1 = static_cast<float>((K > 1) ? NormalizeFrameSpan(refSpecs[1].frameSpan) : 1);
			const float uFrameSpan2 = static_cast<float>((K > 2) ? NormalizeFrameSpan(refSpecs[2].frameSpan) : 1);
			pl_tex fastObjBind = hasFastObjMask ? fastObjMaskTex : dummySampledTex_[0];
			if (coreHeaderCache_.motionGateHdr.empty())
			{
				std::string& hdr = coreHeaderCache_.motionGateHdr;
				hdr = staticGeom;
				if (bilinearWarp)
					hdr += VpvGpu::DefineInt("TD_BILINEAR_WARP", 1);
				hdr += VpvGpu::DefineInt("TD_HAS_BAND_RING_MASK", 1);
				hdr += VpvGpu::DefineInt("TD_HAS_MG_WARP_GAIN", 1);
				hdr += VpvGpu::DefineInt("TD_CLS_OBJECT", static_cast<int>(RegionMotionClass::Object));
				hdr += VpvGpu::DefineInt("TD_CLS_OVERLAY", static_cast<int>(RegionMotionClass::Overlay));
				hdr += VpvGpu::DefineInt("TD_CLS_DYN_TEX", static_cast<int>(RegionMotionClass::DynamicTexture));
				hdr += VpvGpu::DefineInt("TD_MAX_TRAJ_CELLS", kMaxTrajectoryDilationCells);
				hdr += VpvGpu::Define("TD_STILL_SPEED", kStillObjectSpeedPx);
				hdr += VpvGpu::Define("TD_FAST_CUTOFF", kFastObjectCutoffPx);
				hdr += VpvGpu::Define("TD_FAST_FINE_CUTOFF", kFastFineCutoffPx);
				hdr += VpvGpu::Define("TD_HARD_FB_OCCLUSION_PX", kHardFbOcclusionPx);
				hdr += Shaders::CachedBandTapsHeader();
				hdr += Shaders::kCoreHelpers;
				hdr += Shaders::kPass1MotionGateHeader;
			}
			pl_shader_desc d[4] = {
				VpvGpu::Sampled("motion_vec", motionVecTex),
				VpvGpu::Sampled("motion_meta", motionMetaTex),
				VpvGpu::Sampled("fast_object_mask", fastObjBind),
				VpvGpu::Storage("motion_gate", activeMotionGate)
			};
			const bool ringActiveMg = cfg_.enableBandRingCache && (cfg_.sourceBits >= 8 && cfg_.sourceBits <= 16) &&
				(PeakCodeForBits(cfg_.sourceBits) > 0.0) &&
				(p.curCleanTex != inRecYTex_ && p.curCleanTex != inCleanYTex_ && p.curCleanTex != inRefCleanTex_);
			int ringMaskBits = 0;
			if (ringActiveMg)
			{
				for (int rk = 0; rk < K; ++rk)
				{
					const ActiveRefSpec& r = refSpecs[static_cast<size_t>(rk)];
					if (r.useGpuCarry || r.cpuMotionOverriddenByPrepacked || r.cleanSeq == kInvalidBandRingSeq || r.gpuCleanTex == nullptr || r.gpuCleanTex == inRefCleanTex_)
						continue;
					bool commOk = false;
					if (r.cameraHomography.valid)
					{
						const double h8 = r.cameraHomography.h[8];
						if (std::isfinite(h8) && std::fabs(h8) > kHomographyDenominatorFloor)
						{
							const double invH8 = 1.0 / h8;
							const double st = (std::max)({
								std::fabs(r.cameraHomography.h[0] * invH8 - 1.0),
								std::fabs(r.cameraHomography.h[4] * invH8 - 1.0),
								std::fabs(r.cameraHomography.h[1] * invH8),
								std::fabs(r.cameraHomography.h[3] * invH8),
								std::fabs(r.cameraHomography.h[6] * invH8) * static_cast<double>(w),
								std::fabs(r.cameraHomography.h[7] * invH8) * static_cast<double>(h) });
							commOk = std::isfinite(st) && (st <= (1.0 / 16.0));
						}
					}
					else if (r.motion == nullptr && !r.cpuMotionOverriddenByPrepacked &&
					         (p.motionVecTex != nullptr || p.motionMetaTex != nullptr))
					{
						commOk = true;
					}
					if (commOk)
						ringMaskBits |= (1 << rk);
				}
			}
			const float uBandRingRefMask = static_cast<float>(ringMaskBits);
			const float uEnableEvidenceMotionGate = cfg_.enableEvidenceMotionGate ? 1.0f : 0.0f;
			pl_shader_var v[14] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_ref_motion_slot_0", &uRefMotionSlot0),
				VpvGpu::Var("u_ref_motion_slot_1", &uRefMotionSlot1),
				VpvGpu::Var("u_ref_motion_slot_2", &uRefMotionSlot2),
				VpvGpu::Var("u_frame_span_0", &uFrameSpan0),
				VpvGpu::Var("u_frame_span_1", &uFrameSpan1),
				VpvGpu::Var("u_frame_span_2", &uFrameSpan2),
				VpvGpu::Var("u_motion_meta_has_conf", &uMotionMetaHasConf),
				VpvGpu::Var("u_motion_meta_has_fb", &uMotionMetaHasFb),
				VpvGpu::Var("u_enable_hard_fb_gate", &uEnableHardFbGate),
				VpvGpu::Var("u_enable_traj_dilation", &uEnableTrajDilation),
				VpvGpu::Var("u_has_fast_obj_mask", &uHasFastObjMask),
				VpvGpu::Var("u_enable_evidence_motion_gate", &uEnableEvidenceMotionGate),
				VpvGpu::Var("u_band_ring_ref_mask", &uBandRingRefMask)
			};
			if (!runPass("td_v2_p1_motion_gate", coreHeaderCache_.motionGateHdr, Shaders::kPass1MotionGate, d, 4, v, 14,
			             Detail::GroupsFor(K * cw, 16), Detail::GroupsFor(ch, 16), 16, 16))
			{
				resetCarryIfActive();
				return failCore("td_v2_p1_motion_gate dispatch failed", StandInKind::GpuDispatchFailed);
			}
			// Fallback copy ONLY when caller supplied a non-directable external lumaMotionGateTex.
			if (wantExportMg && !directMg && dstMg != nullptr && dstMg->params.w == 3 * cw && dstMg->params.h == ch)
			{
				pl_shader_desc dmg[2] = {
					VpvGpu::Sampled("src_weights", activeMotionGate),
					VpvGpu::Storage("dst_weights", dstMg)
				};
				if (!runPass("td_v2_p1_copy_motion_gate", staticGeom, Shaders::kPass2CopyCellWeights, dmg, 2, nullptr, 0,
				             Detail::GroupsFor(3 * cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_copy_motion_gate dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}
		}

		// ---- PASS 1C Helper: Reference (LDS single-loop H+V) OR RealTime (half-res L/D3 + 1-pass LDS M/H, optional SC-06 RG16) ----
		if (standIns != nullptr)
			standIns->Engage(StandInKind::BandMemoW2);

		auto getRefBandHdrH = [&]() -> const std::string&
		{
			if (coreHeaderCache_.refBandHdrH.empty())
				coreHeaderCache_.refBandHdrH = staticGeom + Shaders::BuildBandTapsHeader(effTopSigma) + Shaders::kCoreHelpers + Shaders::kPass1BandHHeader;
			return coreHeaderCache_.refBandHdrH;
		};
		auto getRefBandHdrHTrack = [&]() -> const std::string&
		{
			if (coreHeaderCache_.refBandHdrHTrack.empty())
				coreHeaderCache_.refBandHdrHTrack = VpvGpu::DefineInt("TD_RING_TRACK_NONFINITE", 1) + getRefBandHdrH();
			return coreHeaderCache_.refBandHdrHTrack;
		};
		auto getRefBandHdrV = [&]() -> const std::string&
		{
			if (coreHeaderCache_.refBandHdrV.empty())
				coreHeaderCache_.refBandHdrV = staticGeom + Shaders::BuildBandTapsHeader(effTopSigma) + Shaders::kPass1BandVHeader;
			return coreHeaderCache_.refBandHdrV;
		};
		auto getRtCurFineHdr = [&]() -> const std::string&
		{
			if (coreHeaderCache_.rtCurFineHdr.empty())
				coreHeaderCache_.rtCurFineHdr = staticGeom + norm16Defines + phaseADefine + Shaders::BuildFineTapHeader(effTopSigma) + Shaders::kCoreHelpers + Shaders::kPass1FullMHHeader;
			return coreHeaderCache_.rtCurFineHdr;
		};
		auto getRtCurFineHdrWarped = [&]() -> const std::string&
		{
			if (coreHeaderCache_.rtCurFineHdrWarped.empty())
				coreHeaderCache_.rtCurFineHdrWarped = VpvGpu::DefineInt("TD_SRC_NORM16", 1) + getRtCurFineHdr();
			return coreHeaderCache_.rtCurFineHdrWarped;
		};
		auto getRtCurFineHdrTrack = [&]() -> const std::string&
		{
			if (coreHeaderCache_.rtCurFineHdrTrack.empty())
				coreHeaderCache_.rtCurFineHdrTrack = VpvGpu::DefineInt("TD_RING_TRACK_NONFINITE", 1) + getRtCurFineHdr();
			return coreHeaderCache_.rtCurFineHdrTrack;
		};
		auto getRtHalf2DHdr = [&]() -> const std::string&
		{
			if (coreHeaderCache_.rtHalf2DHdr.empty())
				coreHeaderCache_.rtHalf2DHdr = staticGeom + norm16Defines + phaseADefine + Shaders::CachedHalfBandTapsHeader() + Shaders::kCoreHelpers + Shaders::kPass1Half2DHeader;
			return coreHeaderCache_.rtHalf2DHdr;
		};

		const size_t shmemBandH = static_cast<size_t>(16 * (16 + 2 * rLow)) * sizeof(float);
		const size_t shmemBandV = static_cast<size_t>((16 + 2 * rLow) * 16) * 4u * sizeof(float);
		const size_t fineTileDim = static_cast<size_t>(16 + 2 * rFine);
		const size_t shmemCurFineDown = (fineTileDim * (fineTileDim + 1u) + fineTileDim * 17u) * sizeof(float);
		const size_t halfTileDim = static_cast<size_t>(16 + 2 * rHLow);
		const size_t shmemHalf2D = (halfTileDim * (halfTileDim + 1u) + halfTileDim * 17u * 2u) * sizeof(float);

		auto runHalf2D = [&](pl_tex halfAreaIn, pl_tex dstRtLD3) -> bool
		{
			pl_shader_var halfRectV[4] = {
				VpvGpu::Var("u_hax0", &uHAx0),
				VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1),
				VpvGpu::Var("u_hay1", &uHAy1)
			};
			pl_shader_desc dh2d[2] = {
				VpvGpu::Sampled("half_area_in", halfAreaIn),
				VpvGpu::Storage("bands_ld3_out", dstRtLD3)
			};
			return runPass("td_v2_p1_half_2d", getRtHalf2DHdr(), Shaders::kPass1Half2D, dh2d, 2, halfRectV, 4, halfGx, halfGy, 16, 16, shmemHalf2D);
		};

		auto runBandDecomp = [&](pl_tex srcTex, pl_tex dstRefFull, pl_tex dstRtMH, pl_tex dstRtLD3, int ringSlot = -1) -> bool
		{
			// Always bind a distinct pl_tex to cur_fallback when srcTex == p.curCleanTex so libplacebo sh_desc
			// never deduplicates src_tex & cur_fallback into one descriptor!
			const bool sameSrcCur = (srcTex == p.curCleanTex);
			float uSameSrcCur = sameSrcCur ? 1.0f : 0.0f;
			pl_tex curFallbackBind = sameSrcCur ? sc.cellFocus : p.curCleanTex;
			const bool trackRing = (ringSlot >= 0 && ringSlot < kBandRingSlots && bandRingFiniteTex_ != nullptr);
			float uRingSlotF = static_cast<float>(trackRing ? ringSlot : 0);
			if (trackRing)
			{
				float zeroSlot = 0.0f;
				pl_tex_transfer_params tp{};
				tp.tex = bandRingFiniteTex_;
				tp.rc.x0 = ringSlot;
				tp.rc.x1 = ringSlot + 1;
				tp.rc.y0 = 0;
				tp.rc.y1 = 1;
				tp.rc.z0 = 0;
				tp.rc.z1 = 1;
				tp.ptr = &zeroSlot;
				pl_tex_upload(gpu, &tp);
			}
			if (!compactBands)
			{
				pl_shader_var rectV[6] = {
					VpvGpu::Var("u_ax0", &uAx0),
					VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1),
					VpvGpu::Var("u_ay1", &uAy1),
					VpvGpu::Var("u_same_src_cur", &uSameSrcCur),
					VpvGpu::Var("u_ring_slot", &uRingSlotF)
				};
				pl_shader_desc dh[4] = {
					VpvGpu::Sampled("src_tex", srcTex),
					VpvGpu::Sampled("cur_fallback", curFallbackBind),
					VpvGpu::Storage("band_tmp_h", sc.bandTmpH),
					VpvGpu::Storage("ring_nonfinite_out", bandRingFiniteTex_)
				};
				if (!runPass(trackRing ? "td_v2_p1_band_h_track" : "td_v2_p1_band_h",
				             trackRing ? getRefBandHdrHTrack() : getRefBandHdrH(), Shaders::kPass1BandH,
				             dh, trackRing ? 4 : 3, rectV, trackRing ? 6 : 5, fullGx, fullGy, 16, 16, shmemBandH))
					return false;
				pl_shader_desc dv[2] = {
					VpvGpu::Sampled("band_tmp_h", sc.bandTmpH),
					VpvGpu::Storage("bands_out", dstRefFull)
				};
				return runPass("td_v2_p1_band_v", getRefBandHdrV(), Shaders::kPass1BandV, dv, 2, rectV, 4, fullGx, fullGy, 16, 16, shmemBandV);
			}

			// Luma Fusion 2 (TD-GPU-OPT-2): 1-pass full-res G_fine + 2x2 area downsample -> 1-pass 2D half-res (L, D3).
			// Stores (gFine, H) in FP32 RG32F dstRtMH; M = gFine - L computed in 1 ALU op at read time (eliminates p1_full_mh!).
			pl_shader_var rectAllV[10] = {
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_hax0", &uHAx0),
				VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1),
				VpvGpu::Var("u_hay1", &uHAy1),
				VpvGpu::Var("u_same_src_cur", &uSameSrcCur),
				VpvGpu::Var("u_ring_slot", &uRingSlotF)
			};
			pl_shader_desc dcf[5] = {
				VpvGpu::Sampled("src_tex", srcTex),
				VpvGpu::Sampled("cur_fallback", curFallbackBind),
				VpvGpu::Storage("bands_mh_out", dstRtMH),
				VpvGpu::Storage("half_area_out", sc.bandHalfTmp),
				VpvGpu::Storage("ring_nonfinite_out", bandRingFiniteTex_)
			};
			const bool srcIsNorm16Warp = (useNorm16Bands && srcTex == sc.warpedVal);
			const std::string& curFineHdrUse = trackRing
				? getRtCurFineHdrTrack()
				: (srcIsNorm16Warp ? getRtCurFineHdrWarped() : getRtCurFineHdr());
			if (!runPass(trackRing ? "td_v2_p1_cur_fine_down_track" : "td_v2_p1_cur_fine_down",
			             curFineHdrUse, Shaders::kPass1CurFineDown,
			             dcf, trackRing ? 5 : 4, rectAllV, trackRing ? 10 : 9, fullGx, fullGy, 16, 16, shmemCurFineDown))
				return false;
			return runHalf2D(sc.bandHalfTmp, dstRtLD3);
		};

		// B2 + Speedup #3 + Stage 4: TRUE pre-warp 4-slot (DelayBudget::kDesignDepth) decoded-frame band ring cache
		// with sourceBits verification, bound-slot protection, and GPU-resident non-finite flag.
		const bool bandRingActive = cfg_.enableBandRingCache && (PeakCodeForBits(cfg_.sourceBits) > 0.0) &&
			(p.curCleanTex != inRecYTex_ && p.curCleanTex != inCleanYTex_ && p.curCleanTex != inRefCleanTex_);
		if (bandRingActive)
		{
			for (BandRingSlot& s : bandRing_)
			{
				if (s.valid && (s.w != w || s.h != h || s.sourceBits != cfg_.sourceBits ||
				                s.compact != compactBands || s.norm16 != useNorm16Bands ||
				                s.topSigma != effTopSigma ||
				                s.active.x0 != ar.x0 || s.active.y0 != ar.y0 || s.active.x1 != ar.x1 || s.active.y1 != ar.y1))
				{
					s.valid = false;
					s.srcTex = nullptr;
					s.seq = 0;
					s.sourceBits = 0;
				}
				// Pre-ensure backing textures across all kBandRingSlots (4) slots so AllocatedPersistentLumaVramBytes
				// matches EstimatedPersistentVramBytes 1:1 on the first active frame (zero lazy-allocation VRAM drift).
				if (compactBands)
				{
					(void)Detail::EnsureTex(gpu, s.mhTex, w, h, fmtBandRG, true, true, false, false);
					(void)Detail::EnsureTex(gpu, s.ld3Tex, wHalf, hHalf, fmtBandRG, true, true, false, false);
				}
				else
				{
					(void)Detail::EnsureTex(gpu, s.fullTex, w, h, fmtRGBA32, true, true, false, false);
				}
			}
		}
		int boundRingSlotForCur = -1;
		int boundRingSlotForRef[kMaxGpuRefs] = { -1, -1, -1 };
		struct BandRingRenderGuard
		{
			BandRingSlot* slots = nullptr;
			~BandRingRenderGuard()
			{
				if (slots != nullptr)
					for (int i = 0; i < kBandRingSlots; ++i)
						slots[i].boundInRender = false;
			}
		} bandRingRenderGuard{ bandRing_ };
		auto ringSlotAlreadyBound = [&](int slotIdx) -> bool
		{
			if (slotIdx < 0) return true;
			if (bandRing_[slotIdx].boundInRender) return true;
			if (boundRingSlotForCur == slotIdx) return true;
			for (int j = 0; j < kMaxGpuRefs; ++j)
				if (boundRingSlotForRef[j] == slotIdx) return true;
			return false;
		};
		auto findBandRingSlot = [&](pl_tex srcTex, uint64_t seqKey) -> int
		{
			if (!bandRingActive || srcTex == nullptr || seqKey == kInvalidBandRingSeq)
				return -1;
			for (int i = 0; i < kBandRingSlots; ++i)
			{
				if (bandRing_[i].valid && bandRing_[i].srcTex == srcTex && bandRing_[i].seq == seqKey &&
				    bandRing_[i].sourceBits == cfg_.sourceBits && bandRing_[i].topSigma == effTopSigma)
				{
					bandRing_[i].lruTick = ++bandRingTick_;
					bandRing_[i].boundInRender = true;
					return i;
				}
			}
			return -1;
		};
		// Upfront pre-bind any already-warm current/reference slots so cold-ref allocation never evicts a sibling warm ref!
		if (bandRingActive)
		{
			if (p.curLowBandTex == nullptr && p.curCleanTex != nullptr && p.seq != kInvalidBandRingSeq)
			{
				for (int i = 0; i < kBandRingSlots; ++i)
				{
					if (bandRing_[i].valid && bandRing_[i].srcTex == p.curCleanTex &&
					    bandRing_[i].seq == p.seq && bandRing_[i].sourceBits == cfg_.sourceBits &&
					    bandRing_[i].topSigma == effTopSigma)
					{
						bandRing_[i].boundInRender = true;
						break;
					}
				}
			}
			for (int rk = 0; rk < K; ++rk)
			{
				const ActiveRefSpec& rs = refSpecs[static_cast<size_t>(rk)];
				if (rs.useGpuCarry || rs.gpuCleanTex == nullptr || rs.cleanSeq == kInvalidBandRingSeq)
					continue;
				for (int i = 0; i < kBandRingSlots; ++i)
				{
					if (bandRing_[i].valid && bandRing_[i].srcTex == rs.gpuCleanTex &&
					    bandRing_[i].seq == rs.cleanSeq && bandRing_[i].sourceBits == cfg_.sourceBits)
					{
						bandRing_[i].boundInRender = true;
						break;
					}
				}
			}
		}
		auto isSeqProtectedInRender = [&](const BandRingSlot& s) -> bool
		{
			if (!s.valid)
				return false;
			for (size_t pi = 0; pi < protectedBandRingCount_; ++pi)
			{
				if (protectedBandRingSeqs_[pi] != kInvalidBandRingSeq && s.seq == protectedBandRingSeqs_[pi])
					return true;
			}
			return false;
		};
		auto allocBandRingSlot = [&](pl_tex srcTex, uint64_t seqKey) -> int
		{
			if (!bandRingActive || srcTex == nullptr || seqKey == kInvalidBandRingSeq)
				return -1;
			int pick = -1;
			uint64_t bestTick = UINT64_MAX;
			for (int pass = 0; pass < 2 && pick < 0; ++pass)
			{
				for (int i = 0; i < kBandRingSlots; ++i)
				{
					if (ringSlotAlreadyBound(i)) continue;
					if (pass == 0 && isSeqProtectedInRender(bandRing_[i])) continue;
					if (!bandRing_[i].valid) { pick = i; break; }
					if (bandRing_[i].lruTick < bestTick) { bestTick = bandRing_[i].lruTick; pick = i; }
				}
			}
			if (pick < 0)
				return -1;
			BandRingSlot& slot = bandRing_[pick];
			bool okAlloc = false;
			if (compactBands)
			{
				okAlloc = Detail::EnsureTex(gpu, slot.mhTex, w, h, fmtBandRG, true, true, false, false) &&
				          Detail::EnsureTex(gpu, slot.ld3Tex, wHalf, hHalf, fmtBandRG, true, true, false, false);
			}
			else
			{
				okAlloc = Detail::EnsureTex(gpu, slot.fullTex, w, h, fmtRGBA32, true, true, false, false);
			}
			if (!okAlloc)
			{
				slot.valid = false;
				slot.srcTex = nullptr;
				slot.seq = 0;
				slot.sourceBits = 0;
				return -1;
			}
			slot.valid = false; // Marked valid only after runBandDecomp succeeds!
			slot.srcTex = srcTex;
			slot.seq = seqKey;
			slot.w = w;
			slot.h = h;
			slot.sourceBits = cfg_.sourceBits;
			slot.active = ar;
			slot.compact = compactBands;
			slot.norm16 = useNorm16Bands;
			slot.topSigma = ClampHBandTopSigma(cfg_.hBandTopSigma);
			slot.boundInRender = true;
			slot.lruTick = ++bandRingTick_;
			return pick;
		};

		// Preserve arena-owned curBandsMH handle BEFORE bandRing_ aliasing so Pass 4 smooth-guard scratch
		// NEVER overwrites a persistent bandRing_[slot].mhTex!
		pl_tex arenaCurBandsMH = sc.curBandsMH;

		// Decompose current frame grain-free clean into curBands.
		// SOTA #10 (kBandMemo): when caller supplies a valid precomputed low band L = G(kSigmaBase),
		// skip the current-frame coarse low-band H+V blur passes in ONE single fused shader pass!
		if (p.curLowBandTex != nullptr)
		{
			const bool memoIsHalf = (p.curLowBandTex->params.w == wHalf && p.curLowBandTex->params.h == hHalf &&
			                         (wHalf != w || hHalf != h));
			// OPUS-L1: In Preset::Reference with full-res curLowBandTex, compute exact full-res G(sqrt(6.0^2 - 2.5^2)) D3
			// directly in LDS (16.2 KB) instead of 2x2 box downsampling!
			const bool memoFullD3 = (!compactBands && !memoIsHalf);
			size_t shmemMemo = 0;
			if (memoFullD3)
			{
				const size_t fDiffDim = static_cast<size_t>(16 + 2 * phys.rFDiff);
				shmemMemo = (fineTileDim * fineTileDim + fineTileDim * 16u +
				             fDiffDim * fDiffDim + fDiffDim * 16u) * sizeof(float);
			}
			else
			{
				const size_t hDiffDim = static_cast<size_t>(10 + 2 * phys.rHDiff);
				shmemMemo = (fineTileDim * fineTileDim + fineTileDim * 16u +
				             hDiffDim * hDiffDim + hDiffDim * 10u + 100u) * sizeof(float);
			}

			std::string& memoHdr = coreHeaderCache_.memoHdr[memoIsHalf ? 1u : 0u];
			if (memoHdr.empty())
			{
				memoHdr = staticGeom + norm16Defines;
				memoHdr += VpvGpu::DefineInt("TD_MEMO_COMPACT", compactBands ? 1 : 0);
				memoHdr += VpvGpu::DefineInt("TD_MEMO_IS_HALF", memoIsHalf ? 1 : 0);
				memoHdr += VpvGpu::DefineInt("TD_MEMO_FULL_D3", memoFullD3 ? 1 : 0);
				memoHdr += Shaders::BuildFineTapHeader(effTopSigma);
				memoHdr += memoFullD3 ? Shaders::CachedFullDiffTapHeader() : Shaders::CachedHalfDiffTapHeader();
				memoHdr += Shaders::kCoreHelpers;
				memoHdr += Shaders::kHalfBandSamplerHelper;
				memoHdr += Shaders::kPass1BandFromMemoHeader;
			}

			pl_shader_var rectAllV[8] = {
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_hax0", &uHAx0),
				VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1),
				VpvGpu::Var("u_hay1", &uHAy1)
			};
			bool memoOk = false;
			if (!compactBands)
			{
				pl_shader_desc dm[3] = {
					VpvGpu::Sampled("src_tex", p.curCleanTex),
					VpvGpu::Sampled("cur_low_band", p.curLowBandTex),
					VpvGpu::Storage("bands_out", sc.curBands)
				};
				memoOk = runPass("td_v2_p1_band_from_memo", memoHdr, Shaders::kPass1BandFromMemo,
				                 dm, 3, rectAllV, 8, fullGx, fullGy, 16, 16, shmemMemo);
			}
			else
			{
				pl_shader_desc dm[4] = {
					VpvGpu::Sampled("src_tex", p.curCleanTex),
					VpvGpu::Sampled("cur_low_band", p.curLowBandTex),
					VpvGpu::Storage("bands_mh_out", sc.curBandsMH),
					VpvGpu::Storage("bands_ld3_out", sc.curBandsLD3)
				};
				memoOk = runPass("td_v2_p1_band_from_memo", memoHdr, Shaders::kPass1BandFromMemo,
				                 dm, 4, rectAllV, 8, fullGx, fullGy, 16, 16, shmemMemo);
			}
			if (!memoOk)
			{
				resetCarryIfActive();
				return failCore("td_v2_p1_band_from_memo current clean dispatch failed", StandInKind::GpuDispatchFailed);
			}
			oc.usedExternalBandMemo = true;
		}
		else
		{
			const int curRingHit = p.cacheCurBandsInRing ? findBandRingSlot(p.curCleanTex, p.seq) : -1;
			if (curRingHit >= 0)
			{
				boundRingSlotForCur = curRingHit;
				if (compactBands) { sc.curBandsMH = bandRing_[curRingHit].mhTex; sc.curBandsLD3 = bandRing_[curRingHit].ld3Tex; }
				else              { sc.curBands = bandRing_[curRingHit].fullTex; }
				++oc.bandRingHits;
			}
			else
			{
				const int curRingNew = p.cacheCurBandsInRing ? allocBandRingSlot(p.curCleanTex, p.seq) : -1;
				if (curRingNew >= 0)
				{
					pl_tex dstFull = compactBands ? sc.curBands : bandRing_[curRingNew].fullTex;
					pl_tex dstMH = compactBands ? bandRing_[curRingNew].mhTex : sc.curBandsMH;
					pl_tex dstLD3 = compactBands ? bandRing_[curRingNew].ld3Tex : sc.curBandsLD3;
					if (!runBandDecomp(p.curCleanTex, dstFull, dstMH, dstLD3, curRingNew))
					{
						resetCarryIfActive();
						return failCore("td_v2_p1_band current clean dispatch failed", StandInKind::GpuDispatchFailed);
					}
					bandRing_[curRingNew].valid = true;
					boundRingSlotForCur = curRingNew;
					if (compactBands) { sc.curBandsMH = dstMH; sc.curBandsLD3 = dstLD3; }
					else              { sc.curBands = dstFull; }
				}
				else if (!runBandDecomp(p.curCleanTex, sc.curBands, sc.curBandsMH, sc.curBandsLD3))
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_band current clean dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}
		}

		// ---- PASS 1B + 1C: Reverse-Order Warp (k = K-1 .. 0) + Band Decomp ----
		// Hardware-profiled RTX 3050 Ti optimal: separate p1_warp (zero halo duplication) + 2-pass p1_cur_fine_down/p1_half_2d,
		// OR when enableBandRingCache is active (B2 + Speedup #3): TRUE pre-warp 3-frame band ring (1 band split per unique frame!).
		auto getWarpHdr = [&]() -> const std::string&
		{
			if (coreHeaderCache_.warpHdr.empty())
			{
				coreHeaderCache_.warpHdr = staticGeom + norm16Defines + phaseADefine +
					(bilinearWarp ? VpvGpu::DefineInt("TD_BILINEAR_WARP", 1) : std::string()) +
					VpvGpu::DefineInt("TD_CLS_CAMERA", static_cast<int>(RegionMotionClass::Camera)) +
					Shaders::kCoreHelpers + Shaders::kPass1WarpHeader;
			}
			return coreHeaderCache_.warpHdr;
		};
		auto getWarpBandHdr = [&]() -> const std::string&
		{
			if (coreHeaderCache_.warpBandHdr.empty())
			{
				coreHeaderCache_.warpBandHdr = staticGeom + norm16Defines + phaseADefine +
					(bilinearWarp ? VpvGpu::DefineInt("TD_BILINEAR_WARP", 1) : std::string()) +
					VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0) +
					VpvGpu::DefineInt("TD_CLS_CAMERA", static_cast<int>(RegionMotionClass::Camera)) +
					Shaders::kCoreHelpers;
			}
			return coreHeaderCache_.warpBandHdr;
		};
		const size_t shmemWarp = (24u * 25u + 33u) * sizeof(float);
		int curFlagsSlot = 0;

		// C22 / AUD-06 / SEAM-10: Pre-warp bandRing_ reuse (warp(decompose(ref))) is mathematically identical to decompose(warp(ref))
		// Pre-warp bandRing_ commutator guard:
		//  - When CPU CellMotionField is provided (r.motion != nullptr): require exact zero-shift identity across all valid cells (AUD-06).
		//  - When prepacked GPU motion atlas is provided without CPU motion (r.motion == nullptr): allow bandRing_ when homography strain
		//    <= 1/16 and rely on kPass1MotionGate's per-cell shear commutator veto via u_band_ring_ref_mask (M4-06).
		auto ringWarpCommutatorSafe = [&](const ActiveRefSpec& r) -> bool
		{
			if (r.cpuMotionOverriddenByPrepacked)
				return false;
			const bool hasPrepackedTex = (p.motionVecTex != nullptr || p.motionMetaTex != nullptr);
			if (hasPrepackedTex && r.motion != nullptr)
				return false;
			const bool prepackedGpuOnly = (r.motion == nullptr) && hasPrepackedTex;
			if (r.cameraHomography.valid)
			{
				const double h8 = r.cameraHomography.h[8];
				if (!std::isfinite(h8) || std::fabs(h8) <= kHomographyDenominatorFloor)
					return false;
				const double invH8 = 1.0 / h8;
				const double h0 = r.cameraHomography.h[0] * invH8;
				const double h1 = r.cameraHomography.h[1] * invH8;
				const double h2 = r.cameraHomography.h[2] * invH8;
				const double h3 = r.cameraHomography.h[3] * invH8;
				const double h4 = r.cameraHomography.h[4] * invH8;
				const double h5 = r.cameraHomography.h[5] * invH8;
				const double h6 = r.cameraHomography.h[6] * invH8;
				const double h7 = r.cameraHomography.h[7] * invH8;
				if (!std::isfinite(h0) || !std::isfinite(h1) || !std::isfinite(h2) ||
				    !std::isfinite(h3) || !std::isfinite(h4) || !std::isfinite(h5) ||
				    !std::isfinite(h6) || !std::isfinite(h7))
				{
					return false;
				}
				if (prepackedGpuOnly)
				{
					const double strain = (std::max)({
						std::fabs(h0 - 1.0), std::fabs(h4 - 1.0),
						std::fabs(h1), std::fabs(h3),
						std::fabs(h6) * static_cast<double>(w),
						std::fabs(h7) * static_cast<double>(h) });
					return std::isfinite(strain) && (strain <= (1.0 / 16.0));
				}
				const double projTilt = std::fabs(h6) * static_cast<double>(w) + std::fabs(h7) * static_cast<double>(h);
				if (projTilt > 0.0)
					return false;
				if (std::fabs(h0 - 1.0) > 1e-6 || std::fabs(h1) > 1e-6 || std::fabs(h2) > 1e-6 ||
				    std::fabs(h3) > 1e-6 || std::fabs(h4 - 1.0) > 1e-6 || std::fabs(h5) > 1e-6)
				{
					return false;
				}
			}
			if (prepackedGpuOnly)
				return true;
			if (r.motion == nullptr || !r.motion->IsWellFormed(cw, ch))
				return false;
			for (size_t i = 0; i < numCells; ++i)
			{
				if (r.motion->valid[i] == 0u)
					return false;
				if (!std::isfinite(r.motion->vx[i]) || !std::isfinite(r.motion->vy[i]))
					return false;
				if (std::fabs(r.motion->vx[i]) > 1e-6 || std::fabs(r.motion->vy[i]) > 1e-6)
					return false;
			}
			return true;
		};

		int pass1bOrder[kMaxGpuRefs] = { 0, 1, 2 };
		int nPass1bOrder = 0;
		const bool preserveWarpedAnchorForKalman =
			(effTopSigma > 0.0) && p.isConfirmedPeak && cfg_.enableAnchoredCarry &&
			cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
			p.anchoredCarryRefIdx >= 0 && p.anchoredCarryRefIdx < K;
		for (int k = K - 1; k >= 0; --k)
		{
			if (preserveWarpedAnchorForKalman && k == p.anchoredCarryRefIdx)
				continue;
			pass1bOrder[nPass1bOrder++] = k;
		}
		if (preserveWarpedAnchorForKalman)
			pass1bOrder[nPass1bOrder++] = p.anchoredCarryRefIdx;

		bool warpedValHoldsAnchorClean = false;
		for (int ordIdx = 0; ordIdx < nPass1bOrder; ++ordIdx)
		{
			const int k = pass1bOrder[ordIdx];
			const ActiveRefSpec& rSpec = refSpecs[static_cast<size_t>(k)];
			pl_tex refSrcTex = rSpec.gpuCleanTex;
			if (refSrcTex == nullptr)
			{
				if (!Detail::EnsureTex(gpu, inRefCleanTex_, w, h, fmtR32, true, false, true, false) ||
				    !Detail::UploadPlaneR32F(gpu, inRefCleanTex_, *rSpec.cpuClean))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine ref clean upload failed", StandInKind::GpuDispatchFailed);
				}
				refSrcTex = inRefCleanTex_;
			}

			const bool isFirst = (ordIdx == 0);
			const int dstFlagsSlot = isFirst ? 0 : (1 - curFlagsSlot);
			const int srcFlagsSlot = isFirst ? 1 : curFlagsSlot; // Always distinct from dstFlagsSlot (zero SRV/UAV alias!)
			const bool sameRefCur = (refSrcTex == p.curCleanTex);
			const float uRefIdx = static_cast<float>(k);
			const float uMotionSlot = static_cast<float>(rSpec.motionSlot);
			const float uFlagsClear = isFirst ? 1.0f : 0.0f;
			const float uSameRefCur = sameRefCur ? 1.0f : 0.0f;
			const float uUseH = rSpec.cameraHomography.valid ? 1.0f : 0.0f;
			const float uH[9] = {
				static_cast<float>(rSpec.cameraHomography.h[0]),
				static_cast<float>(rSpec.cameraHomography.h[1]),
				static_cast<float>(rSpec.cameraHomography.h[2]),
				static_cast<float>(rSpec.cameraHomography.h[3]),
				static_cast<float>(rSpec.cameraHomography.h[4]),
				static_cast<float>(rSpec.cameraHomography.h[5]),
				static_cast<float>(rSpec.cameraHomography.h[6]),
				static_cast<float>(rSpec.cameraHomography.h[7]),
				static_cast<float>(rSpec.cameraHomography.h[8])
			};

			// B2 + BLOCKER-1 + Speedup #3 + C22: Pre-warp 3-frame decoded-frame band ring cache (only when identity-exact!).
			const bool ringEligible = bandRingActive && !rSpec.useGpuCarry &&
			                          !(preserveWarpedAnchorForKalman && k == p.anchoredCarryRefIdx) &&
			                          rSpec.cleanSeq != kInvalidBandRingSeq &&
			                          refSrcTex != nullptr && refSrcTex != inRefCleanTex_;
			const bool ringExact = ringEligible && ringWarpCommutatorSafe(rSpec);
			if (ringEligible && !ringExact)
				++oc.bandRingWarpFallbackRefs;
			if (ringExact)
			{
				int rSlot = findBandRingSlot(refSrcTex, rSpec.cleanSeq);
				if (rSlot >= 0)
				{
					++oc.bandRingHits;
				}
				else
				{
					rSlot = allocBandRingSlot(refSrcTex, rSpec.cleanSeq);
					if (rSlot >= 0)
					{
						BandRingSlot& slot = bandRing_[rSlot];
						++oc.bandRingMisses;
						pl_tex dstFull = compactBands ? sc.refBands[k] : slot.fullTex;
						pl_tex dstMH = compactBands ? slot.mhTex : sc.refBandsMH[k];
						pl_tex dstLD3 = compactBands ? slot.ld3Tex : sc.refBandsLD3[k];
						if (!runBandDecomp(refSrcTex, dstFull, dstMH, dstLD3, rSlot))
						{
							resetCarryIfActive();
							return failCore("td_v2_p1_band ring ref dispatch failed", StandInKind::GpuDispatchFailed);
						}
						slot.valid = true;
					}
				}
				if (rSlot >= 0)
				{
					++oc.bandRingServedRefs;
					boundRingSlotForRef[k] = rSlot;
					const float uRingSlotWarp = static_cast<float>(rSlot);
					const float uRingCheckNonFinite = (bandRingFiniteTex_ != nullptr) ? 1.0f : 0.0f;
					pl_tex ringNfBind = (bandRingFiniteTex_ != nullptr) ? bandRingFiniteTex_ : dummySampledTex_[0];
					pl_shader_var wbv[20] = {
						VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
						VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
						VpvGpu::Var("u_ref_idx", &uRefIdx),
						VpvGpu::Var("u_motion_slot", &uMotionSlot),
						VpvGpu::Var("u_flags_clear", &uFlagsClear),
						VpvGpu::Var("u_use_homography", &uUseH),
						VpvGpu::Var("u_enable_smooth_warp", &uEnableSmoothWarp),
						VpvGpu::Var("u_ring_slot", &uRingSlotWarp),
						VpvGpu::Var("u_ring_check_nonfinite", &uRingCheckNonFinite),
						VpvGpu::Var("u_h0", &uH[0]), VpvGpu::Var("u_h1", &uH[1]), VpvGpu::Var("u_h2", &uH[2]),
						VpvGpu::Var("u_h3", &uH[3]), VpvGpu::Var("u_h4", &uH[4]), VpvGpu::Var("u_h5", &uH[5]),
						VpvGpu::Var("u_h6", &uH[6]), VpvGpu::Var("u_h7", &uH[7]), VpvGpu::Var("u_h8", &uH[8])
					};
					pl_shader_desc dwb[9] = {
						VpvGpu::Sampled(compactBands ? "src_bands_mh" : "src_bands_full",
						                compactBands ? bandRing_[rSlot].mhTex : bandRing_[rSlot].fullTex),
						VpvGpu::Sampled(compactBands ? "cur_bands_mh" : "cur_bands_full",
						                compactBands ? sc.curBandsMH : sc.curBands),
						VpvGpu::Sampled("ref_clean", refSrcTex),
						VpvGpu::Sampled("ring_nonfinite", ringNfBind),
						VpvGpu::Sampled("motion_vec", motionVecTex),
						VpvGpu::Sampled("motion_meta", motionMetaTex),
						VpvGpu::Sampled("ref_flags_in", sc.refFlags[srcFlagsSlot]),
						VpvGpu::Storage(compactBands ? "dst_bands_mh" : "dst_bands_full",
						                compactBands ? sc.refBandsMH[k] : sc.refBands[k]),
						VpvGpu::Storage("ref_flags_out", sc.refFlags[dstFlagsSlot])
					};
					if (!runPass("td_v2_p1_warp_bands", getWarpBandHdr(), Shaders::kPass1WarpBands,
					             dwb, 9, wbv, 20, fullGx, fullGy, 16, 16))
					{
						resetCarryIfActive();
						return failCore("td_v2_p1_warp_bands dispatch failed", StandInKind::GpuDispatchFailed);
					}
					if (compactBands)
					{
						pl_shader_var whv[20] = {
							VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
							VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
							VpvGpu::Var("u_hax0", &uHAx0), VpvGpu::Var("u_hay0", &uHAy0),
							VpvGpu::Var("u_hax1", &uHAx1), VpvGpu::Var("u_hay1", &uHAy1),
							VpvGpu::Var("u_motion_slot", &uMotionSlot),
							VpvGpu::Var("u_use_homography", &uUseH),
							VpvGpu::Var("u_enable_smooth_warp", &uEnableSmoothWarp),
							VpvGpu::Var("u_h0", &uH[0]), VpvGpu::Var("u_h1", &uH[1]), VpvGpu::Var("u_h2", &uH[2]),
							VpvGpu::Var("u_h3", &uH[3]), VpvGpu::Var("u_h4", &uH[4]), VpvGpu::Var("u_h5", &uH[5]),
							VpvGpu::Var("u_h6", &uH[6]), VpvGpu::Var("u_h7", &uH[7]), VpvGpu::Var("u_h8", &uH[8])
						};
						pl_shader_desc dwh[5] = {
							VpvGpu::Sampled("src_bands_ld3", bandRing_[rSlot].ld3Tex),
							VpvGpu::Sampled("cur_bands_ld3", sc.curBandsLD3),
							VpvGpu::Sampled("motion_vec", motionVecTex),
							VpvGpu::Sampled("motion_meta", motionMetaTex),
							VpvGpu::Storage("dst_bands_ld3", sc.refBandsLD3[k])
						};
						if (!runPass("td_v2_p1_warp_half_ld3", getWarpBandHdr(), Shaders::kPass1WarpHalfLD3,
						             dwh, 5, whv, 20, halfGx, halfGy, 16, 16))
						{
							resetCarryIfActive();
							return failCore("td_v2_p1_warp_half_ld3 dispatch failed", StandInKind::GpuDispatchFailed);
						}
					}
					curFlagsSlot = dstFlagsSlot;
					continue;
				}
			}

			pl_shader_desc dw[7] = {
				VpvGpu::Sampled("ref_clean", refSrcTex),
				VpvGpu::Sampled("cur_clean", sameRefCur ? sc.cellFocus : p.curCleanTex),
				VpvGpu::Sampled("motion_vec", motionVecTex),
				VpvGpu::Sampled("motion_meta", motionMetaTex),
				VpvGpu::Sampled("ref_flags_in", sc.refFlags[srcFlagsSlot]),
				VpvGpu::Storage("warped_val", sc.warpedVal),
				VpvGpu::Storage("ref_flags_out", sc.refFlags[dstFlagsSlot])
			};
			pl_shader_var wv[19] = {
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_ref_idx", &uRefIdx),
				VpvGpu::Var("u_motion_slot", &uMotionSlot),
				VpvGpu::Var("u_flags_clear", &uFlagsClear),
				VpvGpu::Var("u_same_ref_cur", &uSameRefCur),
				VpvGpu::Var("u_use_homography", &uUseH),
				VpvGpu::Var("u_enable_smooth_warp", &uEnableSmoothWarp),
				VpvGpu::Var("u_h0", &uH[0]), VpvGpu::Var("u_h1", &uH[1]), VpvGpu::Var("u_h2", &uH[2]),
				VpvGpu::Var("u_h3", &uH[3]), VpvGpu::Var("u_h4", &uH[4]), VpvGpu::Var("u_h5", &uH[5]),
				VpvGpu::Var("u_h6", &uH[6]), VpvGpu::Var("u_h7", &uH[7]), VpvGpu::Var("u_h8", &uH[8])
			};
			if (!runPass("td_v2_p1_warp", getWarpHdr(), Shaders::kPass1WarpAndGate, dw, 7, wv, 19, fullGx, fullGy, 16, 16, shmemWarp))
			{
				resetCarryIfActive();
				return failCore("td_v2_p1_warp dispatch failed", StandInKind::GpuDispatchFailed);
			}
			curFlagsSlot = dstFlagsSlot;

			auto refWarpIsExactIdentity = [&](const ActiveRefSpec& r) -> bool
			{
				if (r.useGpuCarry || refSrcTex == nullptr || r.cpuMotionOverriddenByPrepacked)
					return false;
				if (p.motionVecTex != nullptr || p.motionMetaTex != nullptr)
					return false;
				if (r.cameraHomography.valid)
				{
					const double h8 = r.cameraHomography.h[8];
					if (!std::isfinite(h8) || std::fabs(h8) <= kHomographyDenominatorFloor)
						return false;
					const double invH8 = 1.0 / h8;
					if (r.cameraHomography.h[0] * invH8 != 1.0 || r.cameraHomography.h[4] * invH8 != 1.0 ||
					    r.cameraHomography.h[1] * invH8 != 0.0 || r.cameraHomography.h[2] * invH8 != 0.0 ||
					    r.cameraHomography.h[3] * invH8 != 0.0 || r.cameraHomography.h[5] * invH8 != 0.0 ||
					    r.cameraHomography.h[6] * invH8 != 0.0 || r.cameraHomography.h[7] * invH8 != 0.0)
						return false;
				}
				if (r.motion == nullptr || !r.motion->IsWellFormed(cw, ch))
					return false;
				for (size_t i = 0; i < numCells; ++i)
				{
					if (r.motion->valid[i] == 0u ||
					    !std::isfinite(r.motion->vx[i]) || !std::isfinite(r.motion->vy[i]) ||
					    r.motion->vx[i] != 0.0 || r.motion->vy[i] != 0.0)
						return false;
				}
				return true;
			};
			pl_tex decompSrc = refWarpIsExactIdentity(rSpec) ? refSrcTex : sc.warpedVal;
			if (!runBandDecomp(decompSrc, sc.refBands[k], sc.refBandsMH[k], sc.refBandsLD3[k]))
			{
				resetCarryIfActive();
				return failCore("td_v2_p1_band ref dispatch failed", StandInKind::GpuDispatchFailed);
			}
			warpedValHoldsAnchorClean = (k == p.anchoredCarryRefIdx);
		}
		pl_tex finalRefFlagsTex = sc.refFlags[curFlagsSlot];

		// ---- PASS 1-ANC & PASS 1-DRIFT (UPG-BLKR-3 / H-4 / PROD-GPU-BUG-2): GPU Anchored Carry Held-Out & Real kDrift ----
		bool hasCellDriftTex = false;
		int anchorDriftMode = 0;
		if (p.anchoredCarryRefIdx >= 0 || p.isConfirmedPeak)
		{
			const bool r32Blittable = ((fmtR32->caps & PL_FMT_CAP_BLITTABLE) != 0);
			const bool needClearBar0 = (anchorBarredTex_[0] == nullptr || anchorBarredTex_[0]->params.w != cw ||
			                            anchorBarredTex_[0]->params.h != ch || anchorBarredTex_[0]->params.blit_dst != r32Blittable);
			const bool needClearBar1 = (anchorBarredTex_[1] == nullptr || anchorBarredTex_[1]->params.w != cw ||
			                            anchorBarredTex_[1]->params.h != ch || anchorBarredTex_[1]->params.blit_dst != r32Blittable);
			const bool barReady =
				Detail::EnsureTex(gpu, anchorBarredTex_[0], cw, ch, fmtR32, true, true, true, false, r32Blittable) &&
				Detail::EnsureTex(gpu, anchorBarredTex_[1], cw, ch, fmtR32, true, true, true, false, r32Blittable) &&
				Detail::EnsureTex(gpu, cellDriftTex_, cw, ch, fmtRG32, true, true, false, false);
			if (!barReady)
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine anchorBarred/cellDrift alloc failed", StandInKind::GpuDispatchFailed);
			}
			if (needClearBar0)
				Detail::ClearTexZeroR32WithScratch(gpu, anchorBarredTex_[0], cw, ch, scratchZeroBuf_);
			if (needClearBar1)
				Detail::ClearTexZeroR32WithScratch(gpu, anchorBarredTex_[1], cw, ch, scratchZeroBuf_);
			// PROD-GPU-BUG-2: Always reset anchorBarredTex_[ancBarSlot_] to 0.0 on seed/re-anchor peaks without
			// active anchoredCarryRefIdx (matches CPU TdV2ReferenceEngine.h:3110-3111 even when hasAnchorComposedMotion == false).
			if (p.isConfirmedPeak && p.anchoredCarryRefIdx < 0)
				Detail::ClearTexZeroR32WithScratch(gpu, anchorBarredTex_[ancBarSlot_], cw, ch, scratchZeroBuf_);

			// Speedup #5: Prepare kDrift mode first so anchored-carry frames fuse Held-Out + Drift into ONE single dispatch!
			int driftMode = 0;
			if (p.isConfirmedPeak && p.hasAnchorComposedMotion && p.anchorComposedMotion != nullptr &&
			    p.anchorComposedMotion->IsWellFormed(cw, ch))
			{
				if (Detail::EnsureTex(gpu, inAnchorCompMvTex_, cw, ch, fmtRGBA32, true, false, true, false))
				{
					scratchFloatBuf_.assign(numCells * 4u, 0.0f);
					for (size_t i = 0; i < numCells; ++i)
					{
						scratchFloatBuf_[i * 4u + 0u] = static_cast<float>(p.anchorComposedMotion->vx[i]);
						scratchFloatBuf_[i * 4u + 1u] = static_cast<float>(p.anchorComposedMotion->vy[i]);
						scratchFloatBuf_[i * 4u + 2u] = p.anchorComposedMotion->valid[i] ? 1.0f : 0.0f;
					}
					if (Detail::UploadFloats(gpu, inAnchorCompMvTex_, scratchFloatBuf_.data()))
					{
						if (p.hasDirectPeakToPeakMotion && p.directPeakToPeakMotion != nullptr &&
						    p.directPeakToPeakMotion->IsWellFormed(cw, ch) &&
						    Detail::EnsureTex(gpu, inDirectP2pMvTex_, cw, ch, fmtRGBA32, true, false, true, false))
						{
							scratchFloatBuf_.assign(numCells * 4u, 0.0f);
							for (size_t i = 0; i < numCells; ++i)
							{
								scratchFloatBuf_[i * 4u + 0u] = static_cast<float>(p.directPeakToPeakMotion->vx[i]);
								scratchFloatBuf_[i * 4u + 1u] = static_cast<float>(p.directPeakToPeakMotion->vy[i]);
								scratchFloatBuf_[i * 4u + 2u] = p.directPeakToPeakMotion->valid[i] ? 1.0f : 0.0f;
							}
							if (Detail::UploadFloats(gpu, inDirectP2pMvTex_, scratchFloatBuf_.data()))
								driftMode = 1;
						}
						else if (hasAnchor_ && anchorCleanTex_ != nullptr && anchorW_ == w && anchorH_ == h)
						{
							driftMode = 2;
							oc.driftReducedSearchUsed = true;
							if (standIns != nullptr)
								standIns->Engage(StandInKind::LongPairDrift, "drift: reduced (GPU seeded bilinear search around composed trail)");
						}
					}
				}
			}
			const int srcBarSlot = ancBarSlot_;
			const int dstBarSlot = 1 - srcBarSlot;
			const float uDriftMode = static_cast<float>(driftMode);

			if (p.anchoredCarryRefIdx >= 0 && p.anchoredCarryRefIdx < K)
			{
				// Fused Held-Out Structure Check + Drift Audit in ONE dispatch (12 SRVs non-peak / 16 SRVs peak, 2 UAVs <= CS 5.0!).
				const float uAncIdx = static_cast<float>(p.anchoredCarryRefIdx);
				const float uMidNoiseF = static_cast<float>(2.0 * gains.mid * baseQuantVar);
				const float uBaseQuantF = static_cast<float>(baseQuantVar);
				std::string& ancHdr = coreHeaderCache_.ancHdr[driftMode > 0 ? 1u : 0u];
				if (ancHdr.empty())
				{
					ancHdr = staticGeom + norm16Defines;
					ancHdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
					ancHdr += VpvGpu::DefineInt("TD_ANCHOR_HAS_DRIFT", driftMode > 0 ? 1 : 0);
					ancHdr += VpvGpu::Define("TD_GAIN_LOW", gains.low);
					ancHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
					ancHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
					ancHdr += VpvGpu::Define("TD_ANCHOR_DRIFT_BAR_PX", kAnchorDriftBarPx);
					ancHdr += Shaders::kCoreHelpers;
					if (compactBands)
						ancHdr += Shaders::kHalfBandSamplerHelper;
					ancHdr += Shaders::kBandFetchHelpers;
					ancHdr += Shaders::kPassAnchorHeldOutHeader;
				}

				const float uEnableAsymAnc = cfg_.enableAsymmetricBlindC ? 1.0f : 0.0f;
				pl_shader_var van[16] = {
					VpvGpu::Var("u_anchor_ref_idx", &uAncIdx),
					VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
					VpvGpu::Var("u_hax0", &uHAx0), VpvGpu::Var("u_hay0", &uHAy0),
					VpvGpu::Var("u_hax1", &uHAx1), VpvGpu::Var("u_hay1", &uHAy1),
					VpvGpu::Var("u_mid_noise_floor", &uMidNoiseF),
					VpvGpu::Var("u_base_quant_var", &uBaseQuantF),
					VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
					VpvGpu::Var("u_kappa", &uPixelBoundKappa),
					VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
					VpvGpu::Var("u_drift_mode", &uDriftMode),
					VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymAnc)
				};
				const size_t shAnc = (256u * 6u + 4u) * sizeof(float);
				pl_shader_desc dan[18] = {};
				int nDan = 0;
				if (!compactBands)
				{
					dan[nDan++] = VpvGpu::Sampled("cur_bands", sc.curBands);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_0", sc.refBands[0]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_1", sc.refBands[1]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_2", sc.refBands[2]);
				}
				else
				{
					dan[nDan++] = VpvGpu::Sampled("cur_bands_mh", sc.curBandsMH);
					dan[nDan++] = VpvGpu::Sampled("cur_bands_ld3", sc.curBandsLD3);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_mh_0", sc.refBandsMH[0]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_mh_1", sc.refBandsMH[1]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_mh_2", sc.refBandsMH[2]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_ld3_0", sc.refBandsLD3[0]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_ld3_1", sc.refBandsLD3[1]);
					dan[nDan++] = VpvGpu::Sampled("ref_bands_ld3_2", sc.refBandsLD3[2]);
				}
				dan[nDan++] = VpvGpu::Sampled("ref_flags", finalRefFlagsTex);
				dan[nDan++] = VpvGpu::Sampled("motion_gate_in", activeMotionGate);
				dan[nDan++] = VpvGpu::Sampled("anchor_barred_in", anchorBarredTex_[srcBarSlot]);
				dan[nDan++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
				if (driftMode > 0)
				{
					dan[nDan++] = VpvGpu::Sampled("anchor_comp_mv", inAnchorCompMvTex_ ? inAnchorCompMvTex_ : dummySampledTex_[0]);
					dan[nDan++] = VpvGpu::Sampled("direct_p2p_mv", inDirectP2pMvTex_ ? inDirectP2pMvTex_ : dummySampledTex_[1]);
					dan[nDan++] = VpvGpu::Sampled("cur_clean", p.curCleanTex);
					dan[nDan++] = VpvGpu::Sampled("anchor_clean", (anchorCleanTex_ != nullptr) ? anchorCleanTex_ : dummySampledTex_[2]);
				}
				dan[nDan++] = VpvGpu::Storage("cell_drift_out", cellDriftTex_);
				dan[nDan++] = VpvGpu::Storage("anchor_barred_out", anchorBarredTex_[dstBarSlot]);
				if (!runPass("td_v2_p1_anchor_audit_fused", ancHdr, Shaders::CachedPassAnchorAuditFusedBody().c_str(),
				             dan, nDan, van, 16, cw, ch, 16, 16, shAnc))
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_anchor_audit_fused dispatch failed", StandInKind::GpuDispatchFailed);
				}
				ancBarSlot_ = dstBarSlot;
			}
			else
			{
				if (coreHeaderCache_.drHdr.empty())
					coreHeaderCache_.drHdr = staticGeom + VpvGpu::Define("TD_ANCHOR_DRIFT_BAR_PX", kAnchorDriftBarPx) + Shaders::kCoreHelpers;
				pl_shader_desc ddr[7] = {
					VpvGpu::Sampled("anchor_comp_mv", inAnchorCompMvTex_ ? inAnchorCompMvTex_ : dummySampledTex_[0]),
					VpvGpu::Sampled("direct_p2p_mv", inDirectP2pMvTex_ ? inDirectP2pMvTex_ : dummySampledTex_[1]),
					VpvGpu::Sampled("cur_clean", p.curCleanTex),
					VpvGpu::Sampled("anchor_clean", (anchorCleanTex_ != nullptr) ? anchorCleanTex_ : dummySampledTex_[2]),
					VpvGpu::Sampled("anchor_barred_in", anchorBarredTex_[srcBarSlot]),
					VpvGpu::Storage("cell_drift_out", cellDriftTex_),
					VpvGpu::Storage("anchor_barred_out", anchorBarredTex_[dstBarSlot])
				};
				pl_shader_var vdr[5] = {
					VpvGpu::Var("u_drift_mode", &uDriftMode),
					VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1)
				};
				if (!runPass("td_v2_p1_anchor_drift", coreHeaderCache_.drHdr, Shaders::kPassAnchorDriftAudit,
				             ddr, 7, vdr, 5, cellGx8, cellGy8, 8, 8))
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_anchor_drift dispatch failed", StandInKind::GpuDispatchFailed);
				}
				if (driftMode != 0)
					ancBarSlot_ = dstBarSlot;
			}
			anchorDriftMode = driftMode;
			hasCellDriftTex = true;
		}

		// ---- PASS 2A (Speedup 2 + PROD-GPU-BUG-5): Coalesced 16x16 LDS Cell-Moment Reduction + Fused Focus Guard ----
		if (standIns != nullptr)
			standIns->Engage(StandInKind::FocusMapK32);
		const float uAnchorRefIdx = static_cast<float>(p.anchoredCarryRefIdx);
		const float uHasCellDrift = hasCellDriftTex ? 1.0f : 0.0f;
		pl_tex cellDriftBind = hasCellDriftTex ? cellDriftTex_ : dummySampledTex_[1];
		const bool sameCleanRec = (p.curCleanTex == p.recYTex);
		const float uSameCleanRec = sameCleanRec ? 1.0f : 0.0f;
		const size_t kIdx = static_cast<size_t>((std::max)(1, (std::min)(kMaxGpuRefs, K)) - 1);
		{
			std::string& p2aHdr = coreHeaderCache_.p2aHdr[kIdx];
			if (p2aHdr.empty())
			{
				p2aHdr = staticGeom + norm16Defines + phaseADefine;
				p2aHdr += VpvGpu::DefineInt("TD_REF_K", (std::max)(1, (std::min)(kMaxGpuRefs, K)));
				if (checkerboardStats)
					p2aHdr += VpvGpu::DefineInt("TD_CHECKERBOARD_STATS", 1);
				p2aHdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_NEED_LUMA_STATS", needLumaStats ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_NEED_REGION_AUX", anyRegionFeature ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_HAS_EXT_FOCUS", hasExtFocus ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_FOCUS_MAP_BOKEH_GATE", cfg_.enableFocusMapBokehGate ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_EXPORT_FOCUS_MAP", wantExportFocusMap ? 1 : 0);
				p2aHdr += VpvGpu::Define("TD_BOKEH_FOCUS_LO", cfg_.enableFocusMapBokehGate ? kBokehFocusLo : 0.15);
				p2aHdr += VpvGpu::Define("TD_BOKEH_FOCUS_HI", cfg_.enableFocusMapBokehGate ? kBokehFocusHi : 0.25);
				p2aHdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				p2aHdr += VpvGpu::Define("TD_GAIN_D3", gains.d3);
				p2aHdr += VpvGpu::Define("TD_F_SHARP", fSharp);
				p2aHdr += VpvGpu::Define("TD_F_DEFOCUS", fDefocus);
				p2aHdr += VpvGpu::Define("TD_F_SHIFT_DELTA", fShiftDelta);
				p2aHdr += VpvGpu::Define("TD_HM_PEAK", hmPeakF);
				p2aHdr += VpvGpu::Define("TD_PIXEL_BOUND_SIGMA", phys.pixelBoundSigma);
				p2aHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
				p2aHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				p2aHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				p2aHdr += Shaders::kCoreHelpers;
				if (compactBands)
					p2aHdr += Shaders::kHalfBandSamplerHelper;
				p2aHdr += Shaders::kBandFetchHelpers;
				p2aHdr += Shaders::kPass2CellStatsHeader;
			}

			const float uEnableFocusStandInFeed =
				(cfg_.enableFocusStandInFeed || cfg_.bokehMode == BokehMode::LowMidCellOnly) ? 1.0f : 0.0f;
			pl_shader_var v2a[25] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_hax0", &uHAx0),
				VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1),
				VpvGpu::Var("u_hay1", &uHAy1),
				VpvGpu::Var("u_step_noise_var", &uStepNoiseVar),
				VpvGpu::Var("u_structure_floor", &uStructureFloor),
				VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_has_clean_split", &uHasCleanSplit),
				VpvGpu::Var("u_same_clean_rec", &uSameCleanRec),
				VpvGpu::Var("u_bokeh_mode", &uBokehMode),
				VpvGpu::Var("u_bokeh_match_delta", &uBokehMatchDelta),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
				VpvGpu::Var("u_has_cell_drift", &uHasCellDrift),
				VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
				VpvGpu::Var("u_a2_valid", &uA2Valid),
				VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
				VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh),
				VpvGpu::Var("u_enable_focus_standin_feed", &uEnableFocusStandInFeed),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
				VpvGpu::Var("u_has_region_focus", &uHasRegionFocus)
			};
			const bool p2aBindRegionFocus = anyRegionFeature || hasRegionFocus;
			const int nV2a = p2aBindRegionFocus ? 25 : 24;
			const size_t shmemP2a = (1950u + 64u + 4u) * sizeof(float);
			// Distinct dummy texture (sc.cellWeights is unused in Pass 2A) when curCleanTex aliases recYTex.
			pl_tex p2aCurCleanBind = sameCleanRec ? sc.cellWeights : p.curCleanTex;
			pl_tex p2aRegionFocusBind = hasRegionFocus ? regionFocusTex : dummySampledTex_[2];

			bool ok2a = false;
			pl_shader_desc d2a[22] = {};
			int nD2a = 0;
			if (!compactBands)
			{
				d2a[nD2a++] = VpvGpu::Sampled("cur_bands", sc.curBands);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_0", sc.refBands[0]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_1", sc.refBands[1]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_2", sc.refBands[2]);
			}
			else
			{
				d2a[nD2a++] = VpvGpu::Sampled("cur_bands_mh", sc.curBandsMH);
				d2a[nD2a++] = VpvGpu::Sampled("cur_bands_ld3", sc.curBandsLD3);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_mh_0", sc.refBandsMH[0]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_mh_1", sc.refBandsMH[1]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_mh_2", sc.refBandsMH[2]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_ld3_0", sc.refBandsLD3[0]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_ld3_1", sc.refBandsLD3[1]);
				d2a[nD2a++] = VpvGpu::Sampled("ref_bands_ld3_2", sc.refBandsLD3[2]);
			}
			d2a[nD2a++] = VpvGpu::Sampled("ref_flags", finalRefFlagsTex);
			d2a[nD2a++] = VpvGpu::Sampled("motion_gate", activeMotionGate);
			d2a[nD2a++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
			d2a[nD2a++] = VpvGpu::Sampled("face_mask", faceMaskBind);
			d2a[nD2a++] = VpvGpu::Sampled("rec_y", p.recYTex);
			d2a[nD2a++] = VpvGpu::Sampled("cur_clean", p2aCurCleanBind);
			d2a[nD2a++] = VpvGpu::Sampled("cell_drift", cellDriftBind);
			if (p2aBindRegionFocus)
				d2a[nD2a++] = VpvGpu::Sampled("region_focus_in", p2aRegionFocusBind); // SRV #16 in compact (<= 16 CS 5.0!)
			d2a[nD2a++] = VpvGpu::Storage("cell_focus", sc.cellFocus);
			if (anyRegionFeature)
				d2a[nD2a++] = VpvGpu::Storage("cell_region_aux", cellRegionAuxTex_);
			d2a[nD2a++] = VpvGpu::Storage("cell_ref_energy", cellRefBandEnergyTex_);
			d2a[nD2a++] = VpvGpu::Storage("warp_diag", dstWarpDiag);
			d2a[nD2a++] = VpvGpu::Storage("cell_stats", sc.cellStats);
			if (wantExportFocusMap)
				d2a[nD2a++] = VpvGpu::Storage("luma_focus_map_out", dstLumaFocusMap); // UAV #6 max (<= 8 CS 5.0!)
			ok2a = runPass("td_v2_p2a_cell_stats", coreHeaderCache_.p2aHdr[kIdx], Shaders::CachedPass2CellStatsBody().c_str(), d2a, nD2a, v2a, nV2a, cw, ch, 16, 4, shmemP2a);
			if (!ok2a)
			{
				resetCarryIfActive();
				return failCore("td_v2_p2a_cell_stats dispatch failed", StandInKind::GpuDispatchFailed);
			}
			if (wantExportFocusMap && dstLumaFocusMap == outLumaFocusMapTex_ && outLumaFocusMapTex_ != nullptr)
				lastLumaFocusMapValid_ = true;
		}

		// Optional default-OFF 2-frame same-role statistics-only pooling (TD-U4 / Owner D4(b) / PROD-GPU-BUG-4):
		// Computed BEFORE Pass 2-EB so BOTH Pass 2-EB and Pass 2B see the exact same 2-frame merged moments (1:1 with CPU)!
		// M1: Freeze elapsedSec_ on 3:2 pulldown repeats so temporal cadence/history horizons do not advance on duplicate fields!
		const double frameHzGpu = (std::isfinite(cfg_.sourceHz) && cfg_.sourceHz > 0.0) ? cfg_.sourceHz : kDefaultSourceHz;
		if (!p.isPulldownRepeat)
			elapsedSec_ += (1.0 / frameHzGpu);
		int roleSlot = -1;
		if (p.fadeKeep < 1.0)
		{
			for (int r = 0; r < 3; ++r)
				hasPrevRoleStats_[r] = false;
		}
		else if (cfg_.enableTwoFrameSameRoleStatsPool)
		{
			switch (p.frameRole)
			{
			case QualityPattern::FrameRole::Peak:         roleSlot = 0; break;
			case QualityPattern::FrameRole::Reference:    roleSlot = 1; break;
			case QualityPattern::FrameRole::NonReference: roleSlot = 2; break;
			case QualityPattern::FrameRole::Unknown:
			case QualityPattern::FrameRole::ExactCopy:
			default:                                      roleSlot = -1; break;
			}
		}
		bool roleSlotRolesMatch = (roleSlot >= 0 && hasPrevRoleStats_[roleSlot] && prevRoleStatsTex_[roleSlot] != nullptr &&
		                           prevRoleStatsCw_[roleSlot] == cw && prevRoleStatsCh_[roleSlot] == ch &&
		                           prevRoleStatsK_[roleSlot] == K &&
		                           (elapsedSec_ - prevRoleStatsTimeSec_[roleSlot]) <= kA2eHistoryHorizonSec);
		if (roleSlotRolesMatch)
		{
			for (int i = 0; i < K; ++i)
			{
				if (prevRoleStatsRoles_[roleSlot][i] != refSpecs[static_cast<size_t>(i)].refRole)
				{
					roleSlotRolesMatch = false;
					break;
				}
			}
		}
		const bool canMergePrevRoleStats = roleSlotRolesMatch;
		const float uMergePrevStats = canMergePrevRoleStats ? 1.0f : 0.0f;
		pl_tex prevStatsBind = canMergePrevRoleStats ? prevRoleStatsTex_[roleSlot] : dummySampledTex_[0];

		// ---- PASS 2-EB (TD-U4 / PROD-GPU-BUG-4): Band-Pooled Exact Order-Statistic Median (Torben 24-Step) + Centered tau^2 ----
		const bool asymBlindC = cfg_.enableAsymmetricBlindC;
		const float uEnableAsymBlindC = asymBlindC ? 1.0f : 0.0f;
		const int ebPriorW = asymBlindC ? (3 * kMaxGpuEbRoles) : 3;
		const int ebScratchH = asymBlindC ? (kMaxGpuEbRoles * ch) : ch;
		const int ebHistH = asymBlindC ? (6 * kMaxGpuEbRoles) : 6;
		const bool rgba32Blittable = ((fmtRGBA32->caps & PL_FMT_CAP_BLITTABLE) != 0);
		const bool ebPriorRecreated = (ebPriorTex_ == nullptr || ebPriorTex_->params.w != ebPriorW ||
		                               ebPriorTex_->params.h != 2 || ebPriorTex_->params.blit_dst != rgba32Blittable);
		if (!Detail::EnsureTex(gpu, ebPriorTex_, ebPriorW, 2, fmtRGBA32, true, true, true, true, rgba32Blittable) ||
		    !Detail::EnsureTex(gpu, ebScratchTex_, 3 * cw, ebScratchH, fmtRGBA32, true, true, false, false))
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine ebPriorTex/ebScratchTex alloc failed", StandInKind::GpuDispatchFailed);
		}
		if (ebPriorRecreated)
			ebPriorIsZeroed_ = false;
		static const float kZeroEbHist[32u * static_cast<size_t>(6 * kMaxGpuEbRoles) * 4u] = {};
		if (compactBands)
		{
			// Pre-warm compact RealTime GPU EB-history & counter-summary ring once (1:1 with EstimatedPersistentVramBytes).
			const bool needClearHist0Pre = (ebHistTex_[0] == nullptr || ebHistTex_[0]->params.w != 32 ||
			                                ebHistTex_[0]->params.h != ebHistH || ebHistTex_[0]->params.blit_dst != rgba32Blittable);
			const bool needClearHist1Pre = (ebHistTex_[1] == nullptr || ebHistTex_[1]->params.w != 32 ||
			                                ebHistTex_[1]->params.h != ebHistH || ebHistTex_[1]->params.blit_dst != rgba32Blittable);
			if (Detail::EnsureTex(gpu, ebPriorRawTex_, ebPriorW, 2, fmtRGBA32, true, true, false, false) &&
			    Detail::EnsureTex(gpu, ebHistTex_[0], 32, ebHistH, fmtRGBA32, true, true, true, false, rgba32Blittable) &&
			    Detail::EnsureTex(gpu, ebHistTex_[1], 32, ebHistH, fmtRGBA32, true, true, true, false, rgba32Blittable) &&
			    Detail::EnsureTex(gpu, counterSummaryTex_[0], 3, 1, fmtRGBA32, true, true, false, true) &&
			    Detail::EnsureTex(gpu, counterSummaryTex_[1], 3, 1, fmtRGBA32, true, true, false, true))
			{
				if (needClearHist0Pre)
					ClearTexZeroRgba32(gpu, ebHistTex_[0], kZeroEbHist);
				if (needClearHist1Pre)
					ClearTexZeroRgba32(gpu, ebHistTex_[1], kZeroEbHist);
			}
		}
		pl_tex activeCellWeights = sc.cellWeights;
		pl_tex activeCellDiagC = sc.cellDiagC;
		{
			if (coreHeaderCache_.p2bSharedHdr.empty())
			{
				std::string& p2bSharedHdr = coreHeaderCache_.p2bSharedHdr;
				p2bSharedHdr = staticGeom;
				p2bSharedHdr += VpvGpu::DefineInt("TD_NEED_REGION_AUX", anyRegionFeature ? 1 : 0);
				p2bSharedHdr += VpvGpu::Define("TD_GAIN_LOW", gains.low);
				p2bSharedHdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				p2bSharedHdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				p2bSharedHdr += VpvGpu::Define("TD_GAIN_D3", gains.d3);
				p2bSharedHdr += VpvGpu::Define("TD_F_SHARP", fSharp);
				p2bSharedHdr += VpvGpu::Define("TD_F_DEFOCUS", fDefocus);
				p2bSharedHdr += VpvGpu::Define("TD_ORIGIN_LOW", gains.originLow);
				p2bSharedHdr += VpvGpu::Define("TD_ORIGIN_MID", gains.originMid);
				p2bSharedHdr += VpvGpu::Define("TD_ORIGIN_FINE", gains.originFine);
				p2bSharedHdr += VpvGpu::Define("TD_A2_PEAK_MID_SQ", a2PeakMidSq);
				p2bSharedHdr += VpvGpu::Define("TD_MIN_VAR_RETENTION", TdGuardPort::kMinVarianceRetention);
				p2bSharedHdr += VpvGpu::Define("TD_TRACE_REG", kDefaultTraceRegScale);
				p2bSharedHdr += VpvGpu::Define("TD_SOLVE_FLOOR", kSolveNumericalFloor);
				p2bSharedHdr += VpvGpu::Define("TD_PIVOT_FLOOR", kSolvePivotFloor);
				p2bSharedHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				p2bSharedHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				p2bSharedHdr += VpvGpu::Define("TD_DEPTH_SCALE", depthScale);
				if (bilinearWarp)
					p2bSharedHdr += VpvGpu::DefineInt("TD_BILINEAR_WARP", 1);
				p2bSharedHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
				p2bSharedHdr += Shaders::BuildBandTapsHeader(effTopSigma);
				p2bSharedHdr += Shaders::kCoreHelpers;
				p2bSharedHdr += Shaders::CachedPass2MergeSolveHeader();
			}
			const std::string& p2bSharedHdr = coreHeaderCache_.p2bSharedHdr;

			const bool needEbPrior = cfg_.enableEmpiricalBayesShrinkage || cfg_.enableA2eEmpiricalPrior;
			const bool useGpuEbHist = !p.readbackCellDiag && compactBands;
			float ebBuf[static_cast<size_t>(3 * kMaxGpuEbRoles) * 2u * 4u] = {}; // Up to 12 slots (4 canonical EB role slots x 3 bands) x 2 activity classes x 4 floats (U, tauSq, valid, cnt)
			bool ebPriorUpdatedOnGpu = false;
			if (needEbPrior)
			{
				ebPriorIsZeroed_ = false;
				// 1) Parallel per-cell band-pooled + 2-frame merged c_IV prep -> ebScratchTex_.
				pl_tex ebRegionPriorsBind = hasRegionPriors ? regionPriorsTex : dummySampledTex_[3];
				pl_shader_desc dEbPrep[11] = {};
				int nDEbPrep = 0;
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_stats", sc.cellStats);
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("prev_cell_stats", prevStatsBind);
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_focus", sc.cellFocus);
				if (anyRegionFeature)
				{
					dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_region_aux", cellRegionAuxTex_);
					dEbPrep[nDEbPrep++] = VpvGpu::Sampled("region_priors_in", ebRegionPriorsBind);
				}
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_ref_energy", cellRefBandEnergyTex_);
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("motion_gate", activeMotionGate);
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("motion_vec", motionVecTex);
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
				dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_drift", cellDriftBind);
				dEbPrep[nDEbPrep++] = VpvGpu::Storage("eb_scratch", ebScratchTex_);
				pl_shader_var vEbPrep[29] = {
					VpvGpu::Var("u_k", &uK),
					VpvGpu::Var("u_pool_r_l", &uPoolRL),
					VpvGpu::Var("u_pool_r_m", &uPoolRM),
					VpvGpu::Var("u_pool_r_h", &uPoolRH),
					VpvGpu::Var("u_merge_prev_stats", &uMergePrevStats),
					VpvGpu::Var("u_enable_subpixel_h_debias", &uEnableSubpixelHDebias),
					VpvGpu::Var("u_ref_role_0", &uRefRole0),
					VpvGpu::Var("u_ref_role_1", &uRefRole1),
					VpvGpu::Var("u_ref_role_2", &uRefRole2),
					VpvGpu::Var("u_ref_motion_slot_0", &uRefMotionSlot0),
					VpvGpu::Var("u_ref_motion_slot_1", &uRefMotionSlot1),
					VpvGpu::Var("u_ref_motion_slot_2", &uRefMotionSlot2),
					VpvGpu::Var("u_exact_copy_0", &uExactCopy0),
					VpvGpu::Var("u_exact_copy_1", &uExactCopy1),
					VpvGpu::Var("u_exact_copy_2", &uExactCopy2),
					VpvGpu::Var("u_bokeh_mode", &uBokehMode),
					VpvGpu::Var("u_psd_low", &uPsdLow),
					VpvGpu::Var("u_psd_mid", &uPsdMid),
					VpvGpu::Var("u_psd_fine", &uPsdFine),
					VpvGpu::Var("u_activity_tex_floor", &uActivityTexFloor),
					VpvGpu::Var("u_has_cell_drift", &uHasCellDrift),
					VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
					VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
					VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh),
					VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
					VpvGpu::Var("u_a2_valid", &uA2Valid),
					VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
					VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymBlindC),
					VpvGpu::Var("u_has_region_priors", &uHasRegionPriors)
				};
				const int nVEbPrep = anyRegionFeature ? 29 : 28;
				if (!runPass("td_v2_p2_eb_prep", p2bSharedHdr, Shaders::CachedPass2EbPriorPrepBody().c_str(), dEbPrep, nDEbPrep, vEbPrep, nVEbPrep, cellGx8, cellGy8, 8, 8))
				{
					resetCarryIfActive();
					return failCore("td_v2_p2_eb_prep dispatch failed", StandInKind::GpuDispatchFailed);
				}

				// 2) Parallel (ebPriorW x 2) 1-slice-per-WG radix exact median + centered tau^2.
				// Speedup #2: In live zero-copy RealTime mode, keep A2ePriorHistory 100% GPU-resident via kPass2EbHistoryUpdate
				// (ZERO mid-frame pl_tex_download/upload pipeline stall!).
				bool gpuHistReady = false;
				if (useGpuEbHist)
				{
					if (ebPriorRawTex_ != nullptr && ebHistTex_[0] != nullptr && ebHistTex_[1] != nullptr &&
					    ebPriorRawTex_->params.w == ebPriorW && ebPriorRawTex_->params.h == 2 &&
					    ebHistTex_[0]->params.w == 32 && ebHistTex_[0]->params.h == ebHistH &&
					    ebHistTex_[1]->params.w == 32 && ebHistTex_[1]->params.h == ebHistH)
					{
						gpuHistReady = true;
					}
					else
					{
						const bool needClearHist0 = (ebHistTex_[0] == nullptr || ebHistTex_[0]->params.w != 32 ||
						                             ebHistTex_[0]->params.h != ebHistH || ebHistTex_[0]->params.blit_dst != rgba32Blittable);
						const bool needClearHist1 = (ebHistTex_[1] == nullptr || ebHistTex_[1]->params.w != 32 ||
						                             ebHistTex_[1]->params.h != ebHistH || ebHistTex_[1]->params.blit_dst != rgba32Blittable);
						if (Detail::EnsureTex(gpu, ebPriorRawTex_, ebPriorW, 2, fmtRGBA32, true, true, false, false) &&
						    Detail::EnsureTex(gpu, ebHistTex_[0], 32, ebHistH, fmtRGBA32, true, true, true, false, rgba32Blittable) &&
						    Detail::EnsureTex(gpu, ebHistTex_[1], 32, ebHistH, fmtRGBA32, true, true, true, false, rgba32Blittable))
						{
							if (needClearHist0)
								ClearTexZeroRgba32(gpu, ebHistTex_[0], kZeroEbHist);
							if (needClearHist1)
								ClearTexZeroRgba32(gpu, ebHistTex_[1], kZeroEbHist);
							gpuHistReady = true;
						}
					}
				}

				if (coreHeaderCache_.ebRedHdr.empty())
					coreHeaderCache_.ebRedHdr = staticGeom + Shaders::kPass2EbPriorReduceHeader;
				pl_shader_desc deb[2] = {
					VpvGpu::Sampled("eb_scratch", ebScratchTex_),
					VpvGpu::Storage("eb_prior_out", gpuHistReady ? ebPriorRawTex_ : ebPriorTex_)
				};
				const size_t shmemEb = (256u * 8u + 14u) * sizeof(float);
				if (!runPass("td_v2_p2_eb_prior", coreHeaderCache_.ebRedHdr, Shaders::kPass2EbPriorReduce, deb, 2, nullptr, 0, ebPriorW, 2, 16, 16, shmemEb))
				{
					resetCarryIfActive();
					return failCore("td_v2_p2_eb_prior dispatch failed", StandInKind::GpuDispatchFailed);
				}

				if (gpuHistReady)
				{
					const int srcHist = ebHistSlot_;
					const int dstHist = 1 - srcHist;
					const bool freezeHist = (p.fadeKeep < 1.0) || p.isPulldownRepeat;
					const float uResetCut = ebHistResetPending_ ? 1.0f : 0.0f;
					const float uFreezeHist = freezeHist ? 1.0f : 0.0f;
					const float uElapsedSec = static_cast<float>(elapsedSec_);
					const float uHorizonSec = static_cast<float>(kA2eHistoryHorizonSec);
					const float uFrameRoleF = static_cast<float>(static_cast<int>(p.frameRole));
					const float uWriteSlot = static_cast<float>(ebHistWriteIdx_);
					const float uCapFactor = static_cast<float>(kA2eOverEstimateCapFactor);
					const float uEbHistSlots = static_cast<float>(ebHistH);
					pl_shader_desc dh[4] = {
						VpvGpu::Sampled("eb_prior_in", ebPriorRawTex_),
						VpvGpu::Sampled("eb_hist_in", ebHistTex_[srcHist]),
						VpvGpu::Storage("eb_hist_out", ebHistTex_[dstHist]),
						VpvGpu::Storage("eb_prior_out", ebPriorTex_)
					};
					pl_shader_var vh[8] = {
						VpvGpu::Var("u_reset_cut", &uResetCut),
						VpvGpu::Var("u_freeze_hist", &uFreezeHist),
						VpvGpu::Var("u_elapsed_sec", &uElapsedSec),
						VpvGpu::Var("u_horizon_sec", &uHorizonSec),
						VpvGpu::Var("u_frame_role", &uFrameRoleF),
						VpvGpu::Var("u_write_slot", &uWriteSlot),
						VpvGpu::Var("u_cap_factor", &uCapFactor),
						VpvGpu::Var("u_eb_hist_slots", &uEbHistSlots)
					};
					if (coreHeaderCache_.ebHistHdr.empty())
						coreHeaderCache_.ebHistHdr = staticGeom + Shaders::kCoreHelpers;
					if (!runPass("td_v2_p2_eb_hist", coreHeaderCache_.ebHistHdr, Shaders::kPass2EbHistoryUpdate,
					             dh, 4, vh, 8, 1, 1, ebHistH, 1))
					{
						resetCarryIfActive();
						return failCore("td_v2_p2_eb_hist dispatch failed", StandInKind::GpuDispatchFailed);
					}
					ebHistSlot_ = dstHist;
					ebHistResetPending_ = false;
					if (!freezeHist)
					{
						ebHistWriteIdx_ = (ebHistWriteIdx_ + 1) & 31;
						gpuEbHistoryWarm_ = true;
					}
					ebPriorUpdatedOnGpu = true;
				}
				else
				{
					// Reference / readback path: CPU-identical empty-class fallback + A2ePriorHistory rolling-median cap!
					if (Detail::DownloadFloats(gpu, ebPriorTex_, ebBuf))
					{
						const int nRefSlots = asymBlindC ? kMaxGpuEbRoles : 1;
						for (int rs = 0; rs < nRefSlots; ++rs)
						{
							EmpiricalOwnErrorPrior rawA2e;
							float tauGrid[3][2] = {};
							bool anyV = false;
							for (int ac = 0; ac < 2; ++ac)
							{
								for (int b = 0; b < 3; ++b)
								{
									const size_t slotX = static_cast<size_t>(rs * 3 + b);
									const size_t idx = (static_cast<size_t>(ac) * static_cast<size_t>(ebPriorW) + slotX) * 4u;
									const float uVal = ebBuf[idx + 0u];
									const float tVal = ebBuf[idx + 1u];
									const float vFlag = ebBuf[idx + 2u];
									const float cVal = ebBuf[idx + 3u];
									if (vFlag > 0.5f && std::isfinite(uVal) && uVal >= 0.0f)
									{
										rawA2e.U[b][ac] = static_cast<double>(uVal);
										rawA2e.cellCount[b][ac] = static_cast<uint32_t>(Detail::NonNegRoundToSize(cVal));
										tauGrid[b][ac] = (std::isfinite(tVal) && tVal > 0.0f) ? tVal : 0.0f;
										anyV = true;
									}
								}
							}
							for (int b = 0; b < 3; ++b)
							{
								if (rawA2e.cellCount[b][0] == 0 && rawA2e.cellCount[b][1] > 0)
									rawA2e.U[b][0] = rawA2e.U[b][1];
								else if (rawA2e.cellCount[b][1] == 0 && rawA2e.cellCount[b][0] > 0)
									rawA2e.U[b][1] = rawA2e.U[b][0];
								if (rawA2e.cellCount[b][0] < 2 && rawA2e.cellCount[b][1] >= 2)
									tauGrid[b][0] = tauGrid[b][1];
								else if (rawA2e.cellCount[b][1] < 2 && rawA2e.cellCount[b][0] >= 2)
									tauGrid[b][1] = tauGrid[b][0];
							}
							rawA2e.valid = anyV;
							A2ePriorHistory& histRef = asymBlindC ? a2eHistoryPerRef_[static_cast<size_t>(rs)] : a2eHistory_;
							const EmpiricalOwnErrorPrior effA2e = histRef.ApplyCapAndRecord(
								rawA2e, p.frameRole, cfg_.sourceHz, (p.fadeKeep < 1.0) || p.isPulldownRepeat, false, p.isPulldownRepeat);
							for (int ac = 0; ac < 2; ++ac)
							{
								for (int b = 0; b < 3; ++b)
								{
									const size_t slotX = static_cast<size_t>(rs * 3 + b);
									const size_t idx = (static_cast<size_t>(ac) * static_cast<size_t>(ebPriorW) + slotX) * 4u;
									ebBuf[idx + 0u] = effA2e.valid ? static_cast<float>(effA2e.ForBandClass(b, ac)) : 0.0f;
									ebBuf[idx + 1u] = (effA2e.valid && !effA2e.heldFromHistory && std::isfinite(tauGrid[b][ac]) && tauGrid[b][ac] > 0.0f)
										? tauGrid[b][ac] : 0.0f;
									ebBuf[idx + 2u] = effA2e.valid ? 1.0f : 0.0f;
									ebBuf[idx + 3u] = static_cast<float>(effA2e.cellCount[b][ac]);
								}
							}
						}
					}
					else
					{
						const int numRefSlots = asymBlindC ? kMaxGpuEbRoles : 1;
						for (int rs = 0; rs < numRefSlots; ++rs)
						{
							A2ePriorHistory& histRef = asymBlindC ? a2eHistoryPerRef_[static_cast<size_t>(rs)] : a2eHistory_;
							const EmpiricalOwnErrorPrior effA2e = histRef.ApplyCapAndRecord(
								EmpiricalOwnErrorPrior{}, p.frameRole, cfg_.sourceHz, (p.fadeKeep < 1.0) || p.isPulldownRepeat, false, p.isPulldownRepeat);
							for (int ac = 0; ac < 2; ++ac)
							{
								for (int b = 0; b < 3; ++b)
								{
									const size_t slotX = static_cast<size_t>(rs * 3 + b);
									const size_t idx = (static_cast<size_t>(ac) * static_cast<size_t>(ebPriorW) + slotX) * 4u;
									ebBuf[idx + 0u] = effA2e.valid ? static_cast<float>(effA2e.ForBandClass(b, ac)) : 0.0f;
									ebBuf[idx + 1u] = 0.0f;
									ebBuf[idx + 2u] = effA2e.valid ? 1.0f : 0.0f;
									ebBuf[idx + 3u] = static_cast<float>(effA2e.cellCount[b][ac]);
								}
							}
						}
					}
				}
			}
			// Always initialize ebPriorTex_ when not already written by GPU kPass2EbHistoryUpdate.
			if (!ebPriorUpdatedOnGpu)
			{
				if (needEbPrior)
				{
					ebPriorIsZeroed_ = false;
					if (!Detail::UploadFloats(gpu, ebPriorTex_, ebBuf))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine ebPriorTex upload failed", StandInKind::GpuDispatchFailed);
					}
				}
				else if (!ebPriorIsZeroed_)
				{
					static const float kZeroEbPrior[static_cast<size_t>(3 * kMaxGpuEbRoles) * 2u * 4u] = {};
					if (!ClearTexZeroRgba32(gpu, ebPriorTex_, kZeroEbPrior))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine ebPriorTex upload failed", StandInKind::GpuDispatchFailed);
					}
					ebPriorIsZeroed_ = true;
				}
			}
			else
			{
				ebPriorIsZeroed_ = false;
			}

			// ---- PASS 2B (Speedup 2 + TD-U2/U3/U4 + UPG-BLKR-3/4): Band-Dependent Merge + EB + Active-Set Solve + TdMaps ----
			const bool wantExportLw = cfg_.chromaReuseLumaWeights || p.outLumaCellWeightsTex != nullptr;
			pl_tex dstLw = p.outLumaCellWeightsTex;
			if (wantExportLw && !dstLw && Detail::EnsureTex(gpu, outLumaCellWeightsTex_, 3 * cw, ch, fmtRGBA32, true, true, false, false))
				dstLw = outLumaCellWeightsTex_;
			const bool wantExportLd = (cfg_.chromaReuseLumaWeights && cfg_.enableLeanChromaLumaReuse) || p.outLumaCellDiagCTex != nullptr;
			pl_tex dstLd = p.outLumaCellDiagCTex;
			if (wantExportLd && !dstLd && Detail::EnsureTex(gpu, outLumaCellDiagCTex_, 3 * cw, ch, fmtRGBA32, true, true, false, false))
				dstLd = outLumaCellDiagCTex_;
			const bool directLw = wantExportLw && isSafeDirectExportTarget(dstLw) &&
			                      dstLw != activeMotionGate && dstLw != dstLd;
			const bool directLd = wantExportLd && isSafeDirectExportTarget(dstLd) &&
			                      dstLd != activeMotionGate && dstLd != dstLw;
			if (directLw)
				activeCellWeights = dstLw;
			if (directLd)
				activeCellDiagC = dstLd;

			if (coreHeaderCache_.p2bHdr.empty())
				coreHeaderCache_.p2bHdr = p2bSharedHdr + VpvGpu::Define("TD_ANCHOR_DRIFT_BAR_PX", kAnchorDriftBarPx) + Shaders::CachedPass2SolverHeader();
			float uSolverMode = (cfg_.solverMode == SolverMode::LegacyClipRescale) ? 1.0f : 0.0f;

			pl_tex regionPriorsBind = hasRegionPriors ? regionPriorsTex : dummySampledTex_[3];
			pl_shader_desc d2b[15] = {};
			int nD2b = 0;
			d2b[nD2b++] = VpvGpu::Sampled("cell_stats", sc.cellStats);
			d2b[nD2b++] = VpvGpu::Sampled("prev_cell_stats", prevStatsBind);
			d2b[nD2b++] = VpvGpu::Sampled("eb_prior", ebPriorTex_);
			d2b[nD2b++] = VpvGpu::Sampled("cell_focus", sc.cellFocus);
			if (anyRegionFeature)
			{
				d2b[nD2b++] = VpvGpu::Sampled("cell_region_aux", cellRegionAuxTex_);
				d2b[nD2b++] = VpvGpu::Sampled("region_priors_in", regionPriorsBind);
			}
			d2b[nD2b++] = VpvGpu::Sampled("cell_ref_energy", cellRefBandEnergyTex_);
			d2b[nD2b++] = VpvGpu::Sampled("motion_gate", activeMotionGate);
			d2b[nD2b++] = VpvGpu::Sampled("motion_vec", motionVecTex);
			d2b[nD2b++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
			d2b[nD2b++] = VpvGpu::Sampled("cell_drift", cellDriftBind);
			d2b[nD2b++] = VpvGpu::Storage("cell_weights", activeCellWeights);
			d2b[nD2b++] = VpvGpu::Storage("cell_diag_c", activeCellDiagC);
			d2b[nD2b++] = VpvGpu::Storage("td_maps", dstTdMaps);
			d2b[nD2b++] = VpvGpu::Storage("cell_diag_flags", dstDiagFlags);
			const float uEnableDpbBankV2 = cfg_.enableDpbDetailBankV2 ? 1.0f : 0.0f;
			const float uEnableDpbVoter = (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbAgreementVoter) ? 1.0f : 0.0f;
			pl_shader_var v2b[45] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_pool_r_l", &uPoolRL),
				VpvGpu::Var("u_pool_r_m", &uPoolRM),
				VpvGpu::Var("u_pool_r_h", &uPoolRH),
				VpvGpu::Var("u_estimator", &uEstimator),
				VpvGpu::Var("u_solver_mode", &uSolverMode),
				VpvGpu::Var("u_enable_eb_shrink", &uEnableEbShrink),
				VpvGpu::Var("u_merge_prev_stats", &uMergePrevStats),
				VpvGpu::Var("u_activity_tex_floor", &uActivityTexFloor),
				VpvGpu::Var("u_ref_role_0", &uRefRole0),
				VpvGpu::Var("u_ref_role_1", &uRefRole1),
				VpvGpu::Var("u_ref_role_2", &uRefRole2),
				VpvGpu::Var("u_ref_motion_slot_0", &uRefMotionSlot0),
				VpvGpu::Var("u_ref_motion_slot_1", &uRefMotionSlot1),
				VpvGpu::Var("u_ref_motion_slot_2", &uRefMotionSlot2),
				VpvGpu::Var("u_exact_copy_0", &uExactCopy0),
				VpvGpu::Var("u_exact_copy_1", &uExactCopy1),
				VpvGpu::Var("u_exact_copy_2", &uExactCopy2),
				VpvGpu::Var("u_a2_valid", &uA2Valid),
				VpvGpu::Var("u_a2_sigma_sent", &uA2SigmaSent),
				VpvGpu::Var("u_a2_sigma_zero", &uA2SigmaZero),
				VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
				VpvGpu::Var("u_has_clean_split", &uHasCleanSplit),
				VpvGpu::Var("u_bokeh_mode", &uBokehMode),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
				VpvGpu::Var("u_enable_subpixel_h_debias", &uEnableSubpixelHDebias),
				VpvGpu::Var("u_psd_low", &uPsdLow),
				VpvGpu::Var("u_psd_mid", &uPsdMid),
				VpvGpu::Var("u_psd_fine", &uPsdFine),
				VpvGpu::Var("u_fade_keep", &uFadeKeep),
				VpvGpu::Var("u_use_empirical_u", &uUseEmpiricalU),
				VpvGpu::Var("u_use_a2e_prior", &uUseA2ePrior),
				VpvGpu::Var("u_has_cell_drift", &uHasCellDrift),
				VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
				VpvGpu::Var("u_enable_region_tailoring", &uEnableRegionTailoring),
				VpvGpu::Var("u_bokeh_match_delta", &uBokehMatchDelta),
				VpvGpu::Var("u_enable_region_deband", &uEnableRegionDeband),
				VpvGpu::Var("u_has_step_prior", &uHasStepPrior),
				VpvGpu::Var("u_step_delta", &uStepDelta),
				VpvGpu::Var("u_enable_dpb_bank_v2", &uEnableDpbBankV2),
				VpvGpu::Var("u_enable_dpb_voter", &uEnableDpbVoter),
				VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
				VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymBlindC),
				VpvGpu::Var("u_has_region_priors", &uHasRegionPriors)
			};
			const int nV2b = anyRegionFeature ? 45 : 44;
			if (!runPass("td_v2_p2b_merge_solve", coreHeaderCache_.p2bHdr, Shaders::CachedPass2MergeAndSolveBody().c_str(), d2b, nD2b, v2b, nV2b, cellGx8, cellGy8, 8, 8))
			{
				resetCarryIfActive();
				return failCore("td_v2_p2b_merge_solve dispatch failed", StandInKind::GpuDispatchFailed);
			}

			// Plan 6.6 / CHR-HIGH-3: Export lifetime-safe persistent luma cell weights & explicit RefRole metadata.
			lastLumaActiveRefCount_ = K;
			for (int i = 0; i < 3; ++i)
				lastLumaRefRoles_[i] = (i < K) ? refSpecs[static_cast<size_t>(i)].refRole : -1;
			if (wantExportLw && !directLw && dstLw != nullptr && dstLw->params.w == 3 * cw && dstLw->params.h == ch)
			{
				pl_shader_desc dlw[2] = {
					VpvGpu::Sampled("src_weights", activeCellWeights),
					VpvGpu::Storage("dst_weights", dstLw)
				};
				if (!runPass("td_v2_p2_copy_weights", staticGeom, Shaders::kPass2CopyCellWeights, dlw, 2, nullptr, 0,
				             Detail::GroupsFor(3 * cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
				{
					resetCarryIfActive();
					return failCore("td_v2_p2_copy_weights dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}
			if (wantExportLd && !directLd && dstLd != nullptr && dstLd->params.w == 3 * cw && dstLd->params.h == ch)
			{
				pl_shader_desc dld[2] = {
					VpvGpu::Sampled("src_weights", activeCellDiagC),
					VpvGpu::Storage("dst_weights", dstLd)
				};
				if (!runPass("td_v2_p2_copy_diagc", staticGeom, Shaders::kPass2CopyCellWeights, dld, 2, nullptr, 0,
				             Detail::GroupsFor(3 * cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
				{
					resetCarryIfActive();
					return failCore("td_v2_p2_copy_diagc dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}

			// Save unmerged current frame cell statistics for optional 2-frame same-role pooling (NEVER chains recursively!).
			if (roleSlot >= 0)
			{
				if (Detail::EnsureTex(gpu, prevRoleStatsTex_[roleSlot], 3 * cw, 3 * ch, fmtRGBA32, true, true, false, false))
				{
					pl_shader_desc dcp[2] = {
						VpvGpu::Sampled("src_stats", sc.cellStats),
						VpvGpu::Storage("dst_stats", prevRoleStatsTex_[roleSlot])
					};
					if (runPass("td_v2_p2_copy_stats", staticGeom, Shaders::kPass2CopyCellStats, dcp, 2, nullptr, 0,
					            Detail::GroupsFor(3 * cw, 8), Detail::GroupsFor(3 * ch, 8), 8, 8))
					{
						hasPrevRoleStats_[roleSlot] = true;
						prevRoleStatsCw_[roleSlot] = cw;
						prevRoleStatsCh_[roleSlot] = ch;
						prevRoleStatsK_[roleSlot] = K;
						prevRoleStatsTimeSec_[roleSlot] = elapsedSec_;
						for (int i = 0; i < 3; ++i)
							prevRoleStatsRoles_[roleSlot][i] = (i < K) ? refSpecs[static_cast<size_t>(i)].refRole : -1;
					}
				}
			}
		}

		// ---- PASS 3A: Spatial-Only Weight Interpolation + 3-Sigma Huber Taper + Honest Output Limit (TD-U3) ----
		// Hardware-profiled RTX 3050 Ti optimal: separate p3_blend_bound (2,468 B default-OFF LDS = 100% SM occupancy!)
		// + p4_fused_apply_guard (6,856 B LDS when sameCleanRec = 4 WGs/SM!) — zero 22x22 halo blend duplication!
		const bool runSmoothGuard = cfg_.enableSmoothLayer4Guard && cfg_.ModifiesPixels() && !lmOnlyThisFrame;
		{
			const bool enableDpbEnvClamp = cfg_.enableDpbDetailBankV2 && cfg_.enableDpbNeighborhoodEnvelopeClamp;
			const float uEnableDpbEnvClamp = enableDpbEnvClamp ? 1.0f : 0.0f;
			const bool needNbrClamp = cfg_.enableNeighborhoodSoftClamp || (enableDpbEnvClamp && p.anchoredCarryRefIdx >= 0);
			const bool needDerivedPxEdge = cfg_.enableRegionTailoring && !hasEdgeMapPlane;
			const int effRefK = (std::max)(1, (std::min)(kMaxGpuRefs, K));
			const size_t bHdrIdx =
				static_cast<size_t>(effRefK - 1) * 16u +
				((needNbrClamp ? 1u : 0u) |
				 (needDerivedPxEdge ? 2u : 0u) |
				 (cfg_.enableRegionTailoring ? 4u : 0u) |
				 (cfg_.enableEdgeAwareWeightUpsample ? 8u : 0u));
			std::string& bHdr = coreHeaderCache_.bHdr[bHdrIdx];
			if (bHdr.empty())
			{
				bHdr = staticGeom + norm16Defines + phaseADefine;
				bHdr += VpvGpu::DefineInt("TD_REF_K", effRefK);
				bHdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
				bHdr += VpvGpu::DefineInt("TD_NEED_NBR_CLAMP", needNbrClamp ? 1 : 0);
				bHdr += VpvGpu::DefineInt("TD_NEED_DERIVED_PX_EDGE", needDerivedPxEdge ? 1 : 0);
				bHdr += VpvGpu::DefineInt("TD_P3_REGION_TAILORING", cfg_.enableRegionTailoring ? 1 : 0);
				bHdr += VpvGpu::DefineInt("TD_P3_EDGE_AWARE", cfg_.enableEdgeAwareWeightUpsample ? 1 : 0);
				bHdr += VpvGpu::DefineInt("TD_ACTIVE_CORNER_HUBER_RENORM", cfg_.enableActiveCornerHuberRenorm ? 1 : 0);
				bHdr += VpvGpu::Define("TD_GAIN_LOW", gains.low);
				bHdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				bHdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				bHdr += VpvGpu::Define("TD_A2_PEAK_MID_SQ", a2PeakMidSq);
				bHdr += VpvGpu::Define("TD_HUBER_KNEE_SQ", kHuberKneeSq);
				bHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
				bHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				bHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				bHdr += Shaders::kCoreHelpers;
				if (compactBands)
					bHdr += Shaders::kHalfBandSamplerHelper;
				bHdr += Shaders::kPass3BlendHeader;
			}

			pl_shader_var bv[29] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_hax0", &uHAx0),
				VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1),
				VpvGpu::Var("u_hay1", &uHAy1),
				VpvGpu::Var("u_bx0", &uBx0),
				VpvGpu::Var("u_by0", &uBy0),
				VpvGpu::Var("u_bx1", &uBx1),
				VpvGpu::Var("u_by1", &uBy1),
				VpvGpu::Var("u_xform_8x8", &uXform8x8),
				VpvGpu::Var("u_a2_valid", &uA2Valid),
				VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
				VpvGpu::Var("u_enable_per_corner_huber", &uEnableHuber),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
				VpvGpu::Var("u_enable_edge_aware_upsample", &uEnableEdgeAwareUpsample),
				VpvGpu::Var("u_enable_nbr_soft_clamp", &uEnableNbrSoftClamp),
				VpvGpu::Var("u_enable_dpb_env_clamp", &uEnableDpbEnvClamp),
				VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
				VpvGpu::Var("u_pixel_bound_kappa", &uPixelBoundKappa),
				VpvGpu::Var("u_enable_joint_bound", &uEnableJointBound),
				VpvGpu::Var("u_enable_region_tailoring", &uEnableRegionTailoring),
				VpvGpu::Var("u_enable_region_deband", &uEnableRegionDeband),
				VpvGpu::Var("u_has_edge_map_plane", &uHasEdgeMapPlane),
				VpvGpu::Var("u_has_edge_map_cells", &uHasEdgeMapCells),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly)
			};

			// M1/OPT: td_sh_mh & td_p3_clean_y are compiled out when OFF; td_p3_l sized to (1 + effRefK) * 100!
			const size_t shmemP3a = (18u * 18u * ((needNbrClamp ? 2u : 0u) + (needDerivedPxEdge ? 1u : 0u)) +
			                         (compactBands ? static_cast<size_t>(1 + effRefK) * 100u : 0u) + 27u * 8u + 14u) * sizeof(float);
			pl_tex deltaTarget = runDctPocs ? sc.deltaScratch : dstOutDelta;
			pl_tex edgeMapBind = hasEdgeMapPlane ? edgeMapTex : dummySampledTex_[0];
			pl_tex regionPriorsBind3 = hasEdgeMapCells ? regionPriorsTex : dummySampledTex_[1];
			const char* const p3aBody = Shaders::CachedPass3BlendAndBoundBody().c_str();
			bool ok3a = false;
			if (!compactBands)
			{
				pl_shader_desc db[11] = {
					VpvGpu::Sampled("cur_bands", sc.curBands),
					VpvGpu::Sampled("ref_bands_0", sc.refBands[0]),
					VpvGpu::Sampled("ref_bands_1", sc.refBands[1]),
					VpvGpu::Sampled("ref_bands_2", sc.refBands[2]),
					VpvGpu::Sampled("ref_flags", finalRefFlagsTex),
					VpvGpu::Sampled("cell_weights", activeCellWeights),
					VpvGpu::Sampled("cell_diag_c", activeCellDiagC),
					VpvGpu::Sampled("cell_prior", cellPriorTex),
					VpvGpu::Sampled("edge_map", edgeMapBind),
					VpvGpu::Sampled("region_priors", regionPriorsBind3),
					VpvGpu::Storage("delta_out", deltaTarget)
				};
				ok3a = runPass("td_v2_p3_blend_bound", bHdr, p3aBody, db, 11, bv, 29, fullGx, fullGy, 16, 16, shmemP3a);
			}
			else
			{
				pl_shader_desc db[15] = {
					VpvGpu::Sampled("cur_bands_mh", sc.curBandsMH),
					VpvGpu::Sampled("cur_bands_ld3", sc.curBandsLD3),
					VpvGpu::Sampled("ref_bands_mh_0", sc.refBandsMH[0]),
					VpvGpu::Sampled("ref_bands_mh_1", sc.refBandsMH[1]),
					VpvGpu::Sampled("ref_bands_mh_2", sc.refBandsMH[2]),
					VpvGpu::Sampled("ref_bands_ld3_0", sc.refBandsLD3[0]),
					VpvGpu::Sampled("ref_bands_ld3_1", sc.refBandsLD3[1]),
					VpvGpu::Sampled("ref_bands_ld3_2", sc.refBandsLD3[2]),
					VpvGpu::Sampled("ref_flags", finalRefFlagsTex),
					VpvGpu::Sampled("cell_weights", activeCellWeights),
					VpvGpu::Sampled("cell_diag_c", activeCellDiagC),
					VpvGpu::Sampled("cell_prior", cellPriorTex),
					VpvGpu::Sampled("edge_map", edgeMapBind),
					VpvGpu::Sampled("region_priors", regionPriorsBind3),
					VpvGpu::Storage("delta_out", deltaTarget)
				};
				ok3a = runPass("td_v2_p3_blend_bound", bHdr, p3aBody, db, 15, bv, 29, fullGx, fullGy, 16, 16, shmemP3a);
			}
			if (!ok3a)
			{
				resetCarryIfActive();
				return failCore("td_v2_p3_blend_bound dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}

		// ---- PASS 3B: Optional Codec-Grid-Aligned 8x8 DCT-II STRICT/CELL POCS (strictly requires real P_B, TD-U3) ----
		if (runDctPocs)
		{
			const float uHasExplicitPb = 1.0f;

			if (coreHeaderCache_.p3bDctHdr.empty())
			{
				std::string& pHdr = coreHeaderCache_.p3bDctHdr;
				pHdr = staticGeom;
				pHdr += VpvGpu::DefineInt("TD_POCS_HAS_STEP_SCALE", 1);
				pHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				pHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				pHdr += Shaders::CachedDctBasisHeader();
				pHdr += Shaders::kCoreHelpers;
				pHdr += Shaders::kPass3bDctHeader;
			}
			pl_shader_desc dp[7] = {
				VpvGpu::Sampled("delta_in", sc.deltaScratch),
				VpvGpu::Sampled("cur_clean", p.curCleanTex),
				VpvGpu::Sampled("pred_clean", p.codecModelPbTex),
				VpvGpu::Sampled("cell_focus", sc.cellFocus),
				VpvGpu::Sampled("ref_flags", finalRefFlagsTex),
				VpvGpu::Sampled("cell_prior", cellPriorTex),
				VpvGpu::Storage("delta_out", dstOutDelta)
			};
			pl_shader_var pv[11] = {
				VpvGpu::Var("u_bx0", &uBx0),
				VpvGpu::Var("u_by0", &uBy0),
				VpvGpu::Var("u_bx1", &uBx1),
				VpvGpu::Var("u_by1", &uBy1),
				VpvGpu::Var("u_pocs_iters", &uPocsIters),
				VpvGpu::Var("u_residual_mode", &uResidualMode),
				VpvGpu::Var("u_step_delta", &uStepDelta),
				VpvGpu::Var("u_deadzone_phi", &uDeadZonePhi),
				VpvGpu::Var("u_peak_code", &uPeakCode),
				VpvGpu::Var("u_has_explicit_pb", &uHasExplicitPb),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale)
			};
			const size_t shmemBytes = (5u * 64u) * sizeof(float);
			if (!runPass("td_v2_p3_dct_pocs", coreHeaderCache_.p3bDctHdr, Shaders::kPass3bDctPocs, dp, 7, pv, 11,
			             Detail::GroupsFor(w, 8), Detail::GroupsFor(h, 8), 8, 8, shmemBytes))
			{
				resetCarryIfActive();
				return failCore("td_v2_p3_dct_pocs dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}

		// ---- PASS 4 (Speedup 4 + Speedup #4b + M1 + Fable L-3 + Pass 4 realTimeLmOnly): Fused Recompose + Layer-4 Guard ----
		const bool p4WriteOutClean = needOutClean && (dstOutClean != nullptr);
		const bool p4WriteCarryClean = !p.isPulldownRepeat && needCarryClean && carryWritesAllowed && (carryCleanTex_ != nullptr);
		if (!carryWritesAllowed && !p.isPulldownRepeat && needCarryClean)
			++oc.noSplitCarrySkips; // P-TD C8: carry not written with grain-bearing receivedY
		const size_t p4HdrIdx = (sameCleanRec ? 1u : 0u) | (p4WriteOutClean ? 2u : 0u) | (p4WriteCarryClean ? 4u : 0u);
		// P-TD C1: scratch is a refBandsMH slot (never curBandsMH or bandRing_) when dstOutDelta == sc.deltaScratch so Pass 4 can
		// read curBandsMH with zero aliasing. Invariant: after P4 the only reader of refBandsMH is the Kalman update at
		// p.anchoredCarryRefIdx, so the scratch slot must differ from it (at K=1 the anchor index is 0).
		const int p4ScratchSlot = Detail::SelectP4ScratchRefSlot(p.anchoredCarryRefIdx);
		pl_tex p4SmoothTex = (dstOutDelta == sc.deltaScratch && compactBands && !useNorm16Bands && sc.refBandsMH[p4ScratchSlot] != nullptr)
			? sc.refBandsMH[p4ScratchSlot]
			: sc.deltaScratch;
		if (lmOnlyThisFrame)
		{
			// Pass 4 (Workstream 4 / Owner Option 4): H-band is untouched -> skip Layer-4 G_fine blur & smooth guard!
			std::string& lmHdr = coreHeaderCache_.lmHdr[p4HdrIdx];
			if (lmHdr.empty())
			{
				lmHdr = staticGeom;
				lmHdr += VpvGpu::DefineInt("TD_SAME_CLEAN_REC", sameCleanRec ? 1 : 0);
				lmHdr += VpvGpu::DefineInt("TD_P4_WRITE_OUT_CLEAN", p4WriteOutClean ? 1 : 0);
				lmHdr += VpvGpu::DefineInt("TD_P4_WRITE_CARRY_CLEAN", p4WriteCarryClean ? 1 : 0);
				lmHdr += Shaders::kCoreHelpers;
				lmHdr += Shaders::kPass4ApplyLmOnlyHeader;
			}

			pl_shader_desc dlm[9] = {};
			int nDlm = 0;
			dlm[nDlm++] = VpvGpu::Sampled("rec_y", p.recYTex);
			if (!sameCleanRec)
				dlm[nDlm++] = VpvGpu::Sampled("cur_clean", p.curCleanTex);
			dlm[nDlm++] = VpvGpu::Sampled("delta_in", dstOutDelta);
			dlm[nDlm++] = VpvGpu::Sampled("cell_focus", sc.cellFocus);
			dlm[nDlm++] = VpvGpu::Sampled("cell_diag_flags", dstDiagFlags);
			if (p4WriteOutClean)
				dlm[nDlm++] = VpvGpu::Storage("out_clean", dstOutClean);
			if (p4WriteCarryClean)
				dlm[nDlm++] = VpvGpu::Storage("carry_clean", carryCleanTex_);
			dlm[nDlm++] = VpvGpu::Storage("guard_cell", dstGuardCell);
			dlm[nDlm++] = VpvGpu::Storage("out_y", dstOutY);

			pl_shader_var vlm[6] = {
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_shadow_mode", &uShadowMode),
				VpvGpu::Var("u_fade_keep", &uFadeKeep)
			};
			if (!runPass("td_v2_p4_apply_lm_only", lmHdr, Shaders::kPass4ApplyLmOnly,
			             dlm, nDlm, vlm, 6, cw, ch, 16, 16, 256u * sizeof(uint32_t)))
			{
				resetCarryIfActive();
				return failCore("td_v2_p4_apply_lm_only dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}
		else
		{
			const float uSmoothGuard = runSmoothGuard ? 1.0f : 0.0f;
			pl_tex p4OutY = runSmoothGuard ? p4SmoothTex : dstOutY;
			const bool p4HasTdMaps = phaseAEarlyOut;

			std::string& p4Hdr = coreHeaderCache_.p4Hdr[p4HdrIdx];
			if (p4Hdr.empty())
			{
				p4Hdr = staticGeom + norm16Defines + phaseADefine;
				p4Hdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
				p4Hdr += VpvGpu::DefineInt("TD_SAME_CLEAN_REC", sameCleanRec ? 1 : 0);
				p4Hdr += VpvGpu::DefineInt("TD_P4_WRITE_OUT_CLEAN", p4WriteOutClean ? 1 : 0);
				p4Hdr += VpvGpu::DefineInt("TD_P4_WRITE_CARRY_CLEAN", p4WriteCarryClean ? 1 : 0);
				p4Hdr += VpvGpu::DefineInt("TD_P4_HAS_TD_MAPS", p4HasTdMaps ? 1 : 0);
				p4Hdr += Shaders::BuildFineTapHeader(effTopSigma);
				p4Hdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				p4Hdr += VpvGpu::Define("TD_MIN_VAR_RETENTION", TdGuardPort::kMinVarianceRetention);
				p4Hdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
				p4Hdr += VpvGpu::Define("TD_HUBER_KNEE_SQ", kHuberKneeSq);
				p4Hdr += Shaders::kCoreHelpers;
				p4Hdr += Shaders::kGuardAddBackLawGlsl;
				p4Hdr += Shaders::kPass4FusedApplyGuardHeader;
			}

			pl_shader_desc d4[12] = {};
			int nD4 = 0;
			d4[nD4++] = VpvGpu::Sampled("rec_y", p.recYTex);
			d4[nD4++] = VpvGpu::Sampled("cur_clean", sameCleanRec ? sc.motionGate : p.curCleanTex);
			d4[nD4++] = VpvGpu::Sampled("delta_tex", dstOutDelta);
			d4[nD4++] = VpvGpu::Sampled(compactBands ? "cur_bands_mh" : "cur_bands",
			                            compactBands ? sc.curBandsMH : sc.curBands);
			d4[nD4++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
			d4[nD4++] = VpvGpu::Sampled("cell_focus", sc.cellFocus);
			d4[nD4++] = VpvGpu::Sampled("cell_diag_flags", dstDiagFlags);
			if (p4HasTdMaps)
				d4[nD4++] = VpvGpu::Sampled("td_maps_in", dstTdMaps);
			if (p4WriteOutClean)
				d4[nD4++] = VpvGpu::Storage("out_clean", dstOutClean);
			if (p4WriteCarryClean)
				d4[nD4++] = VpvGpu::Storage("carry_clean", carryCleanTex_);
			d4[nD4++] = VpvGpu::Storage("guard_cell", dstGuardCell);
			d4[nD4++] = VpvGpu::Storage("out_y", p4OutY);

			pl_shader_var v4[10] = {
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_has_clean_split", &uHasCleanSplit),
				VpvGpu::Var("u_same_clean_rec", &uSameCleanRec),
				VpvGpu::Var("u_shadow_mode", &uShadowMode),
				VpvGpu::Var("u_fade_keep", &uFadeKeep),
				VpvGpu::Var("u_smooth_guard", &uSmoothGuard),
				VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh)
			};
			const size_t p4TileSlots = (std::max)(static_cast<size_t>(512u), fineTileDim * fineTileDim);
			const size_t nP4Blurs = sameCleanRec ? 1u : 2u;
			const size_t shmemP4 = (nP4Blurs * p4TileSlots +
			                        nP4Blurs * fineTileDim * 17u +
			                        256u + 3u) * sizeof(float);
			if (!runPass("td_v2_p4_fused_apply_guard", p4Hdr, Shaders::CachedPass4FusedApplyGuardBody().c_str(),
			             d4, nD4, v4, 10, cw, ch, 16, 16, shmemP4))
			{
				resetCarryIfActive();
				return failCore("td_v2_p4_fused_apply_guard dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}

		if (runSmoothGuard)
		{
			// P-TD C7: dilate the per-cell fractions 3x3 before the bilinear interpolation (owner 12-05).
			if (!Detail::EnsureTex(gpu, guardDilTex_, cw, ch, fmtR32, true, true, false, false))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine guardDilTex_ alloc failed", StandInKind::GpuDispatchFailed);
			}
			if (coreHeaderCache_.dilGuardHdr.empty())
				coreHeaderCache_.dilGuardHdr = staticGeom + Shaders::kCoreHelpers;
			pl_shader_desc ddl[2] = {
				VpvGpu::Sampled("guard_cell", dstGuardCell),
				VpvGpu::Storage("guard_dil", guardDilTex_)
			};
			if (!runPass("td_v2_p4c_dilate_guard", coreHeaderCache_.dilGuardHdr, Shaders::kPass4DilateGuard,
			             ddl, 2, nullptr, 0, Detail::GroupsFor(cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
			{
				resetCarryIfActive();
				return failCore("td_v2_p4c_dilate_guard dispatch failed", StandInKind::GpuDispatchFailed);
			}
			if (coreHeaderCache_.sgHdr.empty())
				coreHeaderCache_.sgHdr = staticGeom +
					VpvGpu::DefineInt("TD_FOCUS_MAP_BOKEH_GATE", cfg_.enableFocusMapBokehGate ? 1 : 0) +
					Shaders::kCoreHelpers + Shaders::kPass4SmoothGuardHeader;
			pl_shader_desc dsg[5] = {
				VpvGpu::Sampled("cand_fdiff", p4SmoothTex),
				VpvGpu::Sampled("guard_dil", guardDilTex_),
				VpvGpu::Sampled("cell_focus", sc.cellFocus),
				VpvGpu::Sampled("cell_diag_flags", dstDiagFlags),
				VpvGpu::Storage("out_y", dstOutY)
			};
			pl_shader_var vsg[4] = {
				VpvGpu::Var("u_ax0", &uAx0),
				VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1),
				VpvGpu::Var("u_ay1", &uAy1)
			};
			const size_t shmemSg = 10u * sizeof(float);
			if (!runPass("td_v2_p4b_smooth_guard", coreHeaderCache_.sgHdr, Shaders::kPass4SmoothGuardApply,
			             dsg, 5, vsg, 4, fullGx, fullGy, 16, 16, shmemSg))
			{
				resetCarryIfActive();
				return failCore("td_v2_p4b_smooth_guard dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}

		// Update persistent carry tracking (strictly grain-free carryCleanTex_; M1: untouched on pulldown repeat!).
		const bool isAuxCorePass = (p.seq == kInvalidBandRingSeq);
		if (p4WriteCarryClean && !isAuxCorePass)
		{
			hasCarry_ = true;
			carryW_ = w;
			carryH_ = h;
			carrySeq_ = p.seq;
		}
		// UPG-BLKR-3 + Pass 3C: Progressive multi-keyframe grain-free Kalman bank update or clean peak re-anchor!
		// Frozen during active U7 fade; untouched on 3:2 pulldown repeats!
		const bool coreFadeActive = (p.fadeKeep > 0.0 && p.fadeKeep < 1.0);
		if (p.isConfirmedPeak && cfg_.enableAnchoredCarry)
		{
			if (coreFadeActive)
			{
				oc.fadeFrozenBank = true;
			}
			else if (!carryWritesAllowed)
			{
				// P-TD C8: no upstream split -> bank and anchor frozen (counted); anchor age continues so it expires normally.
				if (!p.isPulldownRepeat && !isAuxCorePass)
					++oc.noSplitCarrySkips;
				if (hasAnchor_ && !p.isPulldownRepeat && !isAuxCorePass)
					++anchorAgeFrames_;
			}
			else if (!p.isPulldownRepeat && !isAuxCorePass && Detail::EnsureTex(gpu, anchorCleanTex_, w, h, fmtR32, true, true, false, false))
			{
				const bool canKalmanGpu = cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
					hasAnchor_ && anchorW_ == w && anchorH_ == h &&
					p.anchoredCarryRefIdx >= 0 && p.anchoredCarryRefIdx < K &&
					anchorPrecTex_[anchorPrecSlot_] != nullptr &&
					Detail::EnsureTex(gpu, anchorPrecTex_[1 - anchorPrecSlot_], cw, ch, fmtRG32, true, true, true, true);
				bool updatedOk = false;
				if (canKalmanGpu)
				{
					const int nextSlot = 1 - anchorPrecSlot_;
					const int maxAgeBank = cfg_.maxDpbBankAgeFrames > 0 ? cfg_.maxDpbBankAgeFrames : 4 * kContractBackRefs;
					const float uMaxBankPrec = (baseQuantVar > 1e-12)
						? static_cast<float>(static_cast<double>(maxAgeBank) / baseQuantVar)
						: 32.0f;
					const bool kalmanUseDirectWarp = (effTopSigma > 0.0) && warpedValHoldsAnchorClean && (sc.warpedVal != nullptr);
					std::string& kHdr = kalmanUseDirectWarp ? coreHeaderCache_.dpbKalmanDirectHdr : coreHeaderCache_.dpbKalmanHdr;
					if (kHdr.empty())
					{
						kHdr = staticGeom + norm16Defines;
						kHdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
						kHdr += VpvGpu::DefineInt("TD_KALMAN_DIRECT_WARP", kalmanUseDirectWarp ? 1 : 0);
						kHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
						kHdr += VpvGpu::Define("TD_ANCHOR_DRIFT_BAR_PX", kAnchorDriftBarPx);
						kHdr += Shaders::kCoreHelpers;
					}
					pl_shader_var kv[10] = {
						VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
						VpvGpu::Var("u_ax0", &uAx0),
						VpvGpu::Var("u_ay0", &uAy0),
						VpvGpu::Var("u_ax1", &uAx1),
						VpvGpu::Var("u_ay1", &uAy1),
						VpvGpu::Var("u_hax0", &uHAx0),
						VpvGpu::Var("u_hay0", &uHAy0),
						VpvGpu::Var("u_hax1", &uHAx1),
						VpvGpu::Var("u_hay1", &uHAy1),
						VpvGpu::Var("u_max_bank_prec", &uMaxBankPrec)
					};
					pl_tex refAncTex = kalmanUseDirectWarp
						? sc.warpedVal
						: (compactBands ? sc.refBandsMH[p.anchoredCarryRefIdx] : sc.refBands[p.anchoredCarryRefIdx]);
					const char* refAncName = kalmanUseDirectWarp
						? "warped_anchor_clean"
						: (compactBands ? "ref_bands_mh_anc" : "ref_bands_anc");
					pl_shader_desc dk[10] = {
						VpvGpu::Sampled("cur_clean", dstOutClean),
						VpvGpu::Sampled(refAncName, refAncTex),
						VpvGpu::Sampled("ref_flags", finalRefFlagsTex),
						VpvGpu::Sampled("anchor_prec_in", anchorPrecTex_[anchorPrecSlot_]),
						VpvGpu::Sampled("cell_drift", cellDriftBind),
						VpvGpu::Sampled("cell_weights", activeCellWeights),
						VpvGpu::Sampled("cell_diag_c", activeCellDiagC),
						VpvGpu::Sampled("cell_diag_flags", dstDiagFlags),
						VpvGpu::Sampled("motion_gate", activeMotionGate),
						VpvGpu::Storage("anchor_clean_out", anchorCleanTex_)
					};
					// Bind 2nd UAV anchor_prec_out (11 total descriptors: 9 SRVs <= 16, 2 UAVs <= 8).
					pl_shader_desc dkAll[11] = {
						dk[0], dk[1], dk[2], dk[3], dk[4], dk[5], dk[6], dk[7], dk[8], dk[9],
						VpvGpu::Storage("anchor_prec_out", anchorPrecTex_[nextSlot])
					};
					if (runPass("td_v2_p4_dpb_kalman_update", kHdr, Shaders::kPassDpbKalmanUpdate, dkAll, 11, kv, 10, fullGx, fullGy, 16, 16))
					{
						anchorPrecSlot_ = nextSlot;
						updatedOk = true;
						if (p.readbackCellDiag)
						{
							scratchFloatBuf_.assign(numCells * 2u, 0.0f);
							if (Detail::DownloadFloats(gpu, anchorPrecTex_[anchorPrecSlot_], scratchFloatBuf_.data()))
							{
								for (size_t ci = 0; ci < numCells; ++ci)
									if (scratchFloatBuf_[ci * 2u + 1u] > 0.5f) ++oc.dpbKalmanUpdatedCells;
							}
						}
					}
				}
				else
				{
					pl_shader_desc da[2] = {
						VpvGpu::Sampled("src_plane", dstOutClean),
						VpvGpu::Storage("dst_plane", anchorCleanTex_)
					};
					if (runPass("td_v2_p4_anchor_update", staticGeom, Shaders::kPassCopyPlaneR32, da, 2, nullptr, 0, fullGx, fullGy, 16, 16))
					{
						updatedOk = true;
						if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
						    Detail::EnsureTex(gpu, anchorPrecTex_[0], cw, ch, fmtRG32, true, true, true, true))
						{
							anchorPrecSlot_ = 0;
							if (coreHeaderCache_.dpbInitPrecHdr.empty())
								coreHeaderCache_.dpbInitPrecHdr = staticGeom + VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar) + Shaders::kCoreHelpers;
							float uHasCellU = 1.0f;
							pl_shader_var pv[1] = { VpvGpu::Var("u_has_cell_u", &uHasCellU) };
							pl_shader_desc dp[3] = {
								VpvGpu::Sampled("cell_weights", activeCellWeights),
								VpvGpu::Sampled("cell_diag_c", activeCellDiagC),
								VpvGpu::Storage("anchor_prec_out", anchorPrecTex_[0])
							};
							if (!runPass("td_v2_p4_dpb_init_prec", coreHeaderCache_.dpbInitPrecHdr, Shaders::kPassDpbInitPrecision, dp, 3, pv, 1, cellGx8, cellGy8, 8, 8))
							{
								resetCarryIfActive();
								return failCore("td_v2_p4_dpb_init_prec dispatch failed", StandInKind::GpuDispatchFailed);
							}
						}
					}
				}
				if (updatedOk)
				{
					hasAnchor_ = true;
					anchorW_ = w;
					anchorH_ = h;
					anchorAgeFrames_ = 1;
					anchorSeq_ = p.seq;
					anchorHomography_ = AnchorHomographyAtReanchor(p.stepCameraHomography);
					anchorSourceTex_ = p.curCleanTex;
					// PROD-GPU-BUG-2: When re-anchoring at a confirmed peak without composed drift audit
					// (anchorDriftMode == 0), clear anchorBarredTex_[ancBarSlot_] to 0.0 for the new span!
					if (anchorDriftMode == 0 && anchorBarredTex_[ancBarSlot_] != nullptr)
						Detail::ClearTexZeroR32WithScratch(gpu, anchorBarredTex_[ancBarSlot_], cw, ch, scratchZeroBuf_);
				}
			}
		}
		else if (hasAnchor_ && !p.isPulldownRepeat && !isAuxCorePass)
		{
			++anchorAgeFrames_;
		}
		if (!isAuxCorePass && !p.isPulldownRepeat)
		{
			hasLastSeq_ = true;
			lastSeq_ = p.seq;
		}
		oc.dispatches = dispatches;
		lastDispatchCount_ = dispatches;

		if (!p.readbackCellDiag)
		{
			// Fable M-9 + Speedup #2 + HIGH-3: Compact 3-texel (12-float = 48-byte) live GPU counter summary readback!
			// Texel (2,0).x counts exact post-motion/post-face/post-focus valid cells (td_maps kValidity > 0.5) for zero-copy coverage-adaptive K!
			bool summaryRead = false;
			const bool useAsyncCsum = phaseAEarlyOut && compactBands;
			const int writeCsumSlot = useAsyncCsum ? csumSlot_ : 0;
			const bool csumAllocOk = cfg_.enableGpuCounterSummary &&
				Detail::EnsureTex(gpu, counterSummaryTex_[writeCsumSlot], 3, 1, fmtRGBA32, true, true, false, true) &&
				(!useAsyncCsum || Detail::EnsureTex(gpu, counterSummaryTex_[1 - writeCsumSlot], 3, 1, fmtRGBA32, true, true, false, true));
			if (csumAllocOk)
			{
				if (coreHeaderCache_.csumHdr.empty())
					coreHeaderCache_.csumHdr = staticGeom + Shaders::kPassCounterSummaryReduceHeader;
				pl_shader_desc dcs[6] = {
					VpvGpu::Sampled("cell_diag_flags", dstDiagFlags),
					VpvGpu::Sampled("guard_cell", dstGuardCell),
					VpvGpu::Sampled("warp_diag", dstWarpDiag),
					VpvGpu::Sampled("cell_focus", sc.cellFocus),
					VpvGpu::Sampled("td_maps", dstTdMaps),
					VpvGpu::Storage("counter_summary", counterSummaryTex_[writeCsumSlot])
				};
				const size_t shmemCs = (256u * 12u) * sizeof(float);
				if (runPass("td_v2_p5_counter_summary", coreHeaderCache_.csumHdr, Shaders::kPassCounterSummaryReduce,
				            dcs, 6, nullptr, 0, 1, 1, 16, 16, shmemCs))
				{
					oc.dispatches = dispatches;
					lastDispatchCount_ = dispatches;
					pl_tex readCsumTex = useAsyncCsum
						? (csumPrevReady_ ? counterSummaryTex_[1 - writeCsumSlot] : nullptr)
						: counterSummaryTex_[writeCsumSlot];
					if (useAsyncCsum)
					{
						csumSlot_ = 1 - writeCsumSlot;
						csumPrevReady_ = true;
					}
					float sBuf[12] = {};
					if (readCsumTex != nullptr && Detail::DownloadFloats(gpu, readCsumTex, sBuf))
					{
						oc.focusVetoCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[0])));
						oc.nonFiniteCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[1])));
						oc.guardViolationCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[2])));
						oc.cellsLimited = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[3])));
						oc.singularCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[4])));
						oc.singleRefA2Cells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[5])));
						oc.faceMaskedCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[6])));
						oc.borderBilinearPixels = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[7])));
						const size_t activeValidCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[8])));
						oc.tdMapsResidualSaturatedCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[11])));
						oc.guardUnreachableCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[9]))); // a2.y
						summaryRead = true;
						if (numCells > 0)
						{
							lastActiveCellFraction_ = RampMath::Clamp01(
								static_cast<double>(activeValidCells) / static_cast<double>(numCells));
						}
						if (standIns != nullptr)
						{
							if (oc.nonFiniteCells > 0)
								standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine live summary: non-finite cell(s)");
							if (oc.singularCells > 0)
								standIns->Engage(StandInKind::SingularSolveClosure, "TdV2GpuEngine live summary: singular covariance cell(s)");
							if (oc.singleRefA2Cells > 0)
								standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
							if (oc.borderBilinearPixels > 0)
								standIns->Engage(StandInKind::BorderBilinearFallback);
							if (oc.cellsLimited > 0)
								standIns->Engage(StandInKind::TransformUnknownBound);
							if (oc.faceMaskedCells > 0)
								standIns->Engage(StandInKind::FaceNonRigidMask);
							if (oc.guardUnreachableCells > 0)
								standIns->Engage(StandInKind::GuardTargetUnreachable, "TdV2GpuEngine live summary: add-back target unreachable");
						}
					}
				}
			}

			// Zero-copy realtime path: engage ALL host-deterministic StandInRegistry tokens cleanly (Rule 4)!
			if (standIns != nullptr)
			{
				const bool hasActiveArea = !ar.Empty();
				// 1. Pass 4 always evaluates Layer-4 TdGuardPort on active cells when K > 0.
				if (K > 0 && hasActiveArea)
					standIns->Engage(StandInKind::GrainGuardW4c);

				// 2. Single-ref / role-unpartnered A1->A2 fallback (mirrors td_find_independent_a1_partner in Pass 2B 1:1).
				if (cfg_.estimator != VarianceEstimator::A2_RoundingCells && K > 0 && hasActiveArea)
				{
					bool anyRefLacksA1Partner = (K == 1);
					if (!anyRefLacksA1Partner)
					{
						for (int k = 0; k < K; ++k)
						{
							const int myRole = refSpecs[static_cast<size_t>(k)].refRole;
							bool foundPartner = false;
							for (int j = 0; j < K; ++j)
							{
								if (j == k)
									continue;
								const int other = refSpecs[static_cast<size_t>(j)].refRole;
								// PROD-GPU-BUG-3: Canonical RefRole (0=PrevPeak, 1=NextPeak, 2=PrevPeak2, 3=Carry);
								// Carry (3) NEVER instruments another ref in A1!
								if (other == 3)
									continue;
								if ((myRole == 0 && (other == 1 || other == 2)) ||
								    (myRole == 1 && (other == 0 || other == 2)) ||
								    (myRole == 2 && (other == 1 || other == 0)) ||
								    (myRole == 3 && other == 1))
								{
									foundPartner = true;
									break;
								}
							}
							if (!foundPartner)
							{
								anyRefLacksA1Partner = true;
								break;
							}
						}
					}
					if (anyRefLacksA1Partner)
						standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
				}

				// 3. TransformUnknownBound: engaged when Pass 3B did not run OR when non-8-aligned remainder strips exist.
				const bool hasRemainderStrips =
					(bxStart > ar.x0) || (bxEnd < ar.x1) || (byStart > ar.y0) || (byEnd < ar.y1);
				if (hasActiveArea && (!runDctPocs || hasRemainderStrips))
					standIns->Engage(StandInKind::TransformUnknownBound);

				// 4. Pass-1 face / non-rigid mask visibility.
				if (p.faceMaskTex != nullptr || cpuFaceMaskedCount > 0)
					standIns->Engage(StandInKind::FaceNonRigidMask);

				// 5. Degenerate or non-finite P7 cameraHomography visibility (Rule 4 / SOTA8-HIGH-1).
				for (int k = 0; k < K; ++k)
				{
					const ActiveRefSpec& rs = refSpecs[static_cast<size_t>(k)];
					if (!rs.cameraHomography.HasDegenerateProjection(ar.x0, ar.y0, ar.x1, ar.y1))
						continue;
					bool mayHaveCamera = (rs.motion == nullptr || rs.motion->cls.empty());
					if (!mayHaveCamera)
					{
						for (RegionMotionClass c : rs.motion->cls)
							if (c == RegionMotionClass::Camera) { mayHaveCamera = true; break; }
					}
					if (mayHaveCamera)
					{
						standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine degenerate or non-finite cameraHomography");
						break;
					}
				}
			}
			if (!summaryRead)
				oc.faceMaskedCells = cpuFaceMaskedCount;
			return true;
		}

		// Read back tiny cell-grid diagnostics & U19 TdMaps.
		oc.tdMaps.resize(numCells);
		scratchMapsBuf_.assign(numCells * 3u * 4u, 0.0f);
		scratchDiagBuf_.assign(numCells * 4u, 0.0f);
		scratchGuardBuf_.assign(numCells * 2u, 0.0f);
		scratchWarpDiagBuf_.assign(numCells * 2u, 0.0f);
		if (!Detail::DownloadTdMapsFloats(gpu, dstTdMaps, scratchMapsBuf_.data()) ||
		    !Detail::DownloadFloats(gpu, dstDiagFlags, scratchDiagBuf_.data()) ||
		    !Detail::DownloadFloats(gpu, dstGuardCell, scratchGuardBuf_.data()) ||
		    !Detail::DownloadFloats(gpu, dstWarpDiag, scratchWarpDiagBuf_.data()))
		{
			resetCarryIfActive();
			return failCore("TdV2GpuEngine diagnostic download failed", StandInKind::GpuDispatchFailed);
		}
		const std::vector<float>& mapsBuf = scratchMapsBuf_;
		const std::vector<float>& diagBuf = scratchDiagBuf_;
		const std::vector<float>& guardBuf = scratchGuardBuf_;
		const std::vector<float>& warpDiagBuf = scratchWarpDiagBuf_;

		bool anyGuardEvaluated = false;
		bool anyBoundEngaged = false;
		size_t activeTdMapCells = 0;
		for (int cy = 0; cy < ch; ++cy)
		{
			for (int cx = 0; cx < cw; ++cx)
			{
				const size_t cIdx = static_cast<size_t>(cy) * cw + cx;
				float packed[TdMapsView::kPlanes][4] = {};
				for (int pl = 0; pl < TdMapsView::kPlanes; ++pl)
				{
					const size_t row = static_cast<size_t>(pl * ch + cy);
					const size_t texel = row * static_cast<size_t>(cw) + static_cast<size_t>(cx);
					for (int c = 0; c < 4; ++c)
						packed[pl][c] = mapsBuf[texel * 4u + static_cast<size_t>(c)];
				}
				oc.tdMaps[cIdx] = TdMapsView::Unpack(packed);
				if (oc.tdMaps[cIdx].f[TdMapsView::kValidity] > 0.5f)
					++activeTdMapCells;
				if (std::isfinite(oc.tdMaps[cIdx].f[TdMapsView::kResidual]) &&
				    oc.tdMaps[cIdx].f[TdMapsView::kResidual] >= kTdMapsHalfMax)
				{
					++oc.tdMapsResidualSaturatedCells;
				}

				if (diagBuf[cIdx * 4u + 0u] > 0.5f)
					++oc.focusVetoCells;
				const bool cellDiagNonFinite = (diagBuf[cIdx * 4u + 1u] > 0.5f);
				if (diagBuf[cIdx * 4u + 2u] > 0.5f)
					++oc.singularCells;
				const unsigned dfWBits = static_cast<unsigned>(Detail::NonNegRoundToSize(diagBuf[cIdx * 4u + 3u]));
				if ((dfWBits & 1u) != 0u)
					++oc.singleRefA2Cells;
				if ((dfWBits & 2u) != 0u)
					++oc.voterCarryVetoCells;

				const unsigned gFlags = static_cast<unsigned>(Detail::NonNegRoundToSize(guardBuf[cIdx * 2u + 1u]));
				if ((gFlags & 2u) != 0u)
					anyGuardEvaluated = true;
				if ((gFlags & 1u) != 0u && guardBuf[cIdx * 2u + 0u] > 0.0f)
					++oc.guardViolationCells;
				if ((gFlags & 16u) != 0u)
					++oc.guardUnreachableCells;
				const bool cellGuardNonFinite = ((gFlags & 4u) != 0u);
				if ((gFlags & 8u) != 0u)
					anyBoundEngaged = true;

				oc.borderBilinearPixels += Detail::NonNegRoundToSize(warpDiagBuf[cIdx * 2u + 0u]);
				const unsigned wMask = static_cast<unsigned>(Detail::NonNegRoundToSize(warpDiagBuf[cIdx * 2u + 1u]));
				const bool cellRefNonFinite = ((wMask & 48u) != 0u);
				if ((wMask & 8u) != 0u)
					++oc.faceMaskedCells;

				// Unique-cell nonFiniteCells counting matching CPU TdV2ReferenceEngine::nonFiniteCellFlag 1:1.
				if (cellDiagNonFinite || cellGuardNonFinite || cellRefNonFinite)
					++oc.nonFiniteCells;
			}
		}

		if (numCells > 0)
			lastActiveCellFraction_ = RampMath::Clamp01(static_cast<double>(activeTdMapCells) / static_cast<double>(numCells));

		// Mirror all visible StandInRegistry engagements identically to TdV2ReferenceEngine.
		if (standIns != nullptr)
		{
			if (oc.borderBilinearPixels > 0)
				standIns->Engage(StandInKind::BorderBilinearFallback);
			if (oc.nonFiniteCells > 0)
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine GPU non-finite closure");
			if (oc.singularCells > 0)
				standIns->Engage(StandInKind::SingularSolveClosure, "TdV2GpuEngine singular covariance solve");
			if (oc.singleRefA2Cells > 0)
				standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
			if (anyGuardEvaluated)
				standIns->Engage(StandInKind::GrainGuardW4c);
			if (anyBoundEngaged)
				standIns->Engage(StandInKind::TransformUnknownBound);
			if (oc.faceMaskedCells > 0)
				standIns->Engage(StandInKind::FaceNonRigidMask);
			if (oc.voterCarryVetoCells > 0)
				standIns->Engage(StandInKind::VoterCarryVetoed, "TdV2GpuEngine Pass 3C L-band 2-vs-1 voter vetoed carry");
			if (oc.guardUnreachableCells > 0)
				standIns->Engage(StandInKind::GuardTargetUnreachable, "TdV2GpuEngine GPU add-back target unreachable");
		}

		return true;
	}

	bool TdV2GpuEngine::EnsurePrivateScratch(pl_gpu gpu, int w, int h, int wHalf, int hHalf, int cw, int ch, bool compactBands, bool useNorm16Bands,
	                          pl_fmt fmtR16, pl_fmt fmtR32, pl_fmt fmtBandRG, pl_fmt fmtRG32, pl_fmt fmtRGBA32, ScratchSet& out)
	{
		bool ok = Detail::EnsureTex(gpu, privWarpedVal_, w, h, useNorm16Bands ? fmtR16 : fmtR32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privRefFlags_[0], w, h, fmtR16, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privRefFlags_[1], w, h, fmtR16, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privDeltaScratch_, w, h, fmtRG32, true, true, false, false) &&
		          (!useNorm16Bands || Detail::EnsureTex(gpu, privDeltaOutScratch_, w, h, fmtRG32, true, true, false, false)) &&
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

		out.warpedVal = privWarpedVal_;
		out.refFlags[0] = privRefFlags_[0];
		out.refFlags[1] = privRefFlags_[1];
		out.deltaScratch = privDeltaScratch_;
		out.deltaOutScratch = useNorm16Bands ? privDeltaOutScratch_ : nullptr;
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

	bool TdV2GpuEngine::PrecomputeBandRingFrame(
		pl_gpu gpu,
		pl_dispatch dispatch,
		uint64_t seq,
		pl_tex srcTex,
		const ActiveRect& active,
		int sourceBits,
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena)
	{
		if (gpu != nullptr && ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);

		const int effBits = (sourceBits == 0) ? cfg_.sourceBits : sourceBits;
		if (!cfg_.IsEnabled() || !cfg_.enableBandRingCache || gpu == nullptr || dispatch == nullptr ||
		    srcTex == nullptr || seq == kInvalidBandRingSeq || effBits < 8 || effBits > 16 || !(PeakCodeForBits(effBits) > 0.0))
			return false;

		const int w = srcTex->params.w;
		const int h = srcTex->params.h;
		if (w <= 0 || h <= 0)
			return false;
		ActiveRect ar = active.Empty() ? ActiveRect{ 0, 0, w, h } : active;
		ar.x0 = (std::max)(0, (std::min)(ar.x0, w));
		ar.y0 = (std::max)(0, (std::min)(ar.y0, h));
		ar.x1 = (std::max)(ar.x0, (std::min)(ar.x1, w));
		ar.y1 = (std::max)(ar.y0, (std::min)(ar.y1, h));
		if (ar.Empty())
			return false;

		ownerGpu_ = gpu;
		scratchShort_ = false;
		const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		const pl_fmt fmtRG16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (fmtR32 == nullptr || fmtRG32 == nullptr || fmtRGBA32 == nullptr)
			return false;

		const bool compactBands = Detail::UseCompactHalfLow(cfg_);
		const bool useNorm16Bands = compactBands && ShouldUseNorm16BandsForBits(cfg_, effBits) && (fmtRG16 != nullptr);
		const pl_fmt fmtBandRG = useNorm16Bands ? fmtRG16 : fmtRG32;
		const VpSkeleton::TexFormat texFmtBandRG = useNorm16Bands ? VpSkeleton::TexFormat::RG16 : VpSkeleton::TexFormat::RG32F;
		const int wHalf = (w + 1) / 2;
		const int hHalf = (h + 1) / 2;

		// Fast path: already warm with matching geometry, sourceBits, active rect, and band representation.
		for (int i = 0; i < kBandRingSlots; ++i)
		{
			if (bandRing_[i].valid && bandRing_[i].srcTex == srcTex && bandRing_[i].seq == seq &&
			    bandRing_[i].w == w && bandRing_[i].h == h && bandRing_[i].sourceBits == effBits &&
			    bandRing_[i].active.x0 == ar.x0 && bandRing_[i].active.y0 == ar.y0 &&
			    bandRing_[i].active.x1 == ar.x1 && bandRing_[i].active.y1 == ar.y1 &&
			    bandRing_[i].compact == compactBands && bandRing_[i].norm16 == useNorm16Bands)
			{
				bandRing_[i].lruTick = ++bandRingTick_;
				return true;
			}
		}

		auto isProtectedSlot = [&](const BandRingSlot& s) -> bool
		{
			if (s.boundInRender)
				return true;
			if (s.valid)
			{
				for (size_t pi = 0; pi < protectedBandRingCount_; ++pi)
				{
					if (protectedBandRingSeqs_[pi] != kInvalidBandRingSeq && s.seq == protectedBandRingSeqs_[pi])
						return true;
				}
			}
			return false;
		};

		// Surgically invalidate only unprotected stale entries (different geometry/sourceBits/mode or recycled srcTex pointer).
		for (BandRingSlot& s : bandRing_)
		{
			if (!s.valid || isProtectedSlot(s))
				continue;
			const bool shapeMismatch = (s.w != w || s.h != h || s.sourceBits != effBits ||
			    s.active.x0 != ar.x0 || s.active.y0 != ar.y0 || s.active.x1 != ar.x1 || s.active.y1 != ar.y1 ||
			    s.compact != compactBands || s.norm16 != useNorm16Bands);
			const bool recycledTex = (s.srcTex == srcTex && s.seq != seq);
			if (shapeMismatch || recycledTex)
			{
				s.valid = false;
				s.srcTex = nullptr;
				s.seq = 0;
				s.sourceBits = 0;
			}
		}

		// Pick first empty unprotected slot, else oldest LRU unprotected slot. Decline cleanly if all 4 slots are protected.
		int pick = -1;
		uint64_t bestTick = UINT64_MAX;
		for (int i = 0; i < kBandRingSlots; ++i)
		{
			if (isProtectedSlot(bandRing_[i]))
				continue;
			if (!bandRing_[i].valid) { pick = i; break; }
			if (bandRing_[i].lruTick < bestTick) { bestTick = bandRing_[i].lruTick; pick = i; }
		}
		if (pick < 0)
			return false;

		// Fail-closed ScratchArena acquisition BEFORE allocating persistent bandRing_ / dummy / finite textures:
		// when arena != nullptr refuses BeginScope or Acquire, return false with ZERO unbudgeted private pl_tex!
		Detail::ArenaScopeGuard scopeGuard(arena, kArenaScope);
		pl_tex tmpTex = nullptr;
		if (arena != nullptr)
		{
			DestroyPrivateScratch(gpu);
			if (!scopeGuard.opened)
			{
				scratchShort_ = true;
				lastError_ = "TdV2GpuEngine::PrecomputeBandRingFrame ScratchArena BeginScope failed";
				return false;
			}
			const VpSkeleton::TexShape shape = compactBands
				? VpSkeleton::TexShape{ static_cast<uint32_t>(wHalf), static_cast<uint32_t>(hHalf), texFmtBandRG }
				: VpSkeleton::TexShape{ static_cast<uint32_t>(w), static_cast<uint32_t>(h), VpSkeleton::TexFormat::RGBA32F };
			tmpTex = arena->Acquire(kArenaOwner, shape);
			if (tmpTex == nullptr)
			{
				scratchShort_ = true;
				lastError_ = "TdV2GpuEngine::PrecomputeBandRingFrame ScratchArena shortage";
				return false;
			}
		}
		else
		{
			if (compactBands)
			{
				if (!Detail::EnsureTex(gpu, privBandHalfTmp_, wHalf, hHalf, fmtBandRG, true, true, false, false))
					return false;
				tmpTex = privBandHalfTmp_;
			}
			else
			{
				if (!Detail::EnsureTex(gpu, privBandTmpH_, w, h, fmtRGBA32, true, true, false, false))
					return false;
				tmpTex = privBandTmpH_;
			}
		}

		if (!EnsureDummySampledTex(gpu, fmtRGBA32))
			return false;
		if (!Detail::EnsureTex(gpu, bandRingFiniteTex_, kBandRingSlots, 1, fmtR32, true, true, true, false))
			return false;

		BandRingSlot& slot = bandRing_[pick];
		bool okAlloc = false;
		if (compactBands)
		{
			okAlloc = Detail::EnsureTex(gpu, slot.mhTex, w, h, fmtBandRG, true, true, false, false) &&
			          Detail::EnsureTex(gpu, slot.ld3Tex, wHalf, hHalf, fmtBandRG, true, true, false, false);
		}
		else
		{
			okAlloc = Detail::EnsureTex(gpu, slot.fullTex, w, h, fmtRGBA32, true, true, false, false);
		}
		if (!okAlloc)
		{
			slot.valid = false;
			slot.srcTex = nullptr;
			slot.seq = 0;
			slot.sourceBits = 0;
			return false;
		}
		slot.valid = false;
		slot.srcTex = srcTex;
		slot.seq = seq;
		slot.w = w;
		slot.h = h;
		slot.sourceBits = effBits;
		slot.active = ar;
		slot.compact = compactBands;
		slot.norm16 = useNorm16Bands;
		slot.topSigma = ClampHBandTopSigma(cfg_.hBandTopSigma);
		slot.lruTick = ++bandRingTick_;

		// Reset non-finite flag for `pick` slot.
		float zeroSlot = 0.0f;
		pl_tex_transfer_params tp{};
		tp.tex = bandRingFiniteTex_;
		tp.rc.x0 = pick;
		tp.rc.x1 = pick + 1;
		tp.rc.y0 = 0;
		tp.rc.y1 = 1;
		tp.rc.z0 = 0;
		tp.rc.z1 = 1;
		tp.ptr = &zeroSlot;
		pl_tex_upload(gpu, &tp);

		const LumaStaticPhysics& phys = GetLumaStaticPhysics();
		const int rFine = phys.rFine;
		const int rLow = phys.rLow;
		const int rHLow = phys.rHLow;
		const int effCellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
		const int cw = (w + effCellPx - 1) / effCellPx;
		const int ch = (h + effCellPx - 1) / effCellPx;
		const int fullGx = Detail::GroupsFor(w, 16);
		const int fullGy = Detail::GroupsFor(h, 16);
		const int halfGx = Detail::GroupsFor(wHalf, 16);
		const int halfGy = Detail::GroupsFor(hHalf, 16);
		// effBits already resolved and validated against PeakCodeForBits(effBits) > 0.0 above.

		const std::string staticGeom = Detail::StaticGeomDefines(w, h, cw, ch, effCellPx);
		std::string norm16Defines;
		if (useNorm16Bands)
		{
			norm16Defines += VpvGpu::DefineInt("TD_BAND_NORM16", 1);
			norm16Defines += VpvGpu::Define("TD_NORM16_PEAK", PeakCodeForBits(effBits));
		}
		const std::string phaseADefine = cfg_.enablePhaseATileEarlyOut ? VpvGpu::DefineInt("TD_PHASE_A_EARLY_OUT", 1) : std::string();

		float uAx0 = static_cast<float>(ar.x0);
		float uAy0 = static_cast<float>(ar.y0);
		float uAx1 = static_cast<float>(ar.x1);
		float uAy1 = static_cast<float>(ar.y1);
		float uHAx0 = static_cast<float>(ar.x0 / 2);
		float uHAy0 = static_cast<float>(ar.y0 / 2);
		float uHAx1 = static_cast<float>((ar.x1 + 1) / 2);
		float uHAy1 = static_cast<float>((ar.y1 + 1) / 2);
		float uSameSrcCur = 1.0f;
		float uRingSlotF = static_cast<float>(pick);

		if (renderKeyArmed_)
			paramSsboPool_.BeginRenderFrame(armedRenderKey_);
		else
			paramSsboPool_.BeginFrame();
		auto runPass = [&](const char* name, const std::string& hdr, const char* body,
		                   const pl_shader_desc* descs, int nDescs,
		                   const pl_shader_var* vars, int nVars,
		                   int gx, int gy, int bx, int by, size_t shmem) -> bool
		{
			return VpvGpu::PassWithParamSsboOverflow(
				gpu, dispatch, paramSsboPool_, name, hdr, body, descs, nDescs, vars, nVars, gx, gy, shmem, bx, by);
		};

		bool ok = false;
		const double effRingTopSigma = ClampHBandTopSigma(cfg_.hBandTopSigma);
		if (!compactBands)
		{
			const size_t shmemBandH = static_cast<size_t>(16 * (16 + 2 * rLow)) * sizeof(float);
			const size_t shmemBandV = static_cast<size_t>((16 + 2 * rLow) * 16) * 4u * sizeof(float);
			const std::string bandTapsHdr = Shaders::BuildBandTapsHeader(effRingTopSigma);
			const std::string hdrH = VpvGpu::DefineInt("TD_RING_TRACK_NONFINITE", 1) +
				staticGeom + bandTapsHdr + Shaders::kCoreHelpers + Shaders::kPass1BandHHeader;
			const std::string hdrV = staticGeom + bandTapsHdr + Shaders::kPass1BandVHeader;
			pl_shader_var rectV[6] = {
				VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_same_src_cur", &uSameSrcCur), VpvGpu::Var("u_ring_slot", &uRingSlotF)
			};
			pl_shader_desc dh[4] = {
				VpvGpu::Sampled("src_tex", srcTex),
				VpvGpu::Sampled("cur_fallback", dummySampledTex_[0]),
				VpvGpu::Storage("band_tmp_h", tmpTex),
				VpvGpu::Storage("ring_nonfinite_out", bandRingFiniteTex_)
			};
			pl_shader_desc dv[2] = {
				VpvGpu::Sampled("band_tmp_h", tmpTex),
				VpvGpu::Storage("bands_out", slot.fullTex)
			};
			ok = runPass("td_v2_p1_band_h_track", hdrH, Shaders::kPass1BandH, dh, 4, rectV, 6, fullGx, fullGy, 16, 16, shmemBandH) &&
			     runPass("td_v2_p1_band_v", hdrV, Shaders::kPass1BandV, dv, 2, rectV, 4, fullGx, fullGy, 16, 16, shmemBandV);
		}
		else
		{
			const size_t fineTileDim = static_cast<size_t>(16 + 2 * rFine);
			const size_t shmemCurFineDown = (fineTileDim * (fineTileDim + 1u) + fineTileDim * 17u) * sizeof(float);
			const size_t halfTileDim = static_cast<size_t>(16 + 2 * rHLow);
			const size_t shmemHalf2D = (halfTileDim * (halfTileDim + 1u) + halfTileDim * 17u * 2u) * sizeof(float);
			const std::string hdrFine = VpvGpu::DefineInt("TD_RING_TRACK_NONFINITE", 1) +
				staticGeom + norm16Defines + phaseADefine + Shaders::BuildFineTapHeader(effRingTopSigma) + Shaders::kCoreHelpers + Shaders::kPass1FullMHHeader;
			const std::string hdrHalf =
				staticGeom + norm16Defines + phaseADefine + Shaders::CachedHalfBandTapsHeader() + Shaders::kCoreHelpers + Shaders::kPass1Half2DHeader;
			pl_shader_var rectAllV[10] = {
				VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_hax0", &uHAx0), VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1), VpvGpu::Var("u_hay1", &uHAy1),
				VpvGpu::Var("u_same_src_cur", &uSameSrcCur), VpvGpu::Var("u_ring_slot", &uRingSlotF)
			};
			pl_shader_desc dcf[5] = {
				VpvGpu::Sampled("src_tex", srcTex),
				VpvGpu::Sampled("cur_fallback", dummySampledTex_[0]),
				VpvGpu::Storage("bands_mh_out", slot.mhTex),
				VpvGpu::Storage("half_area_out", tmpTex),
				VpvGpu::Storage("ring_nonfinite_out", bandRingFiniteTex_)
			};
			pl_shader_var halfRectV[4] = {
				VpvGpu::Var("u_hax0", &uHAx0), VpvGpu::Var("u_hay0", &uHAy0),
				VpvGpu::Var("u_hax1", &uHAx1), VpvGpu::Var("u_hay1", &uHAy1)
			};
			pl_shader_desc dh2d[2] = {
				VpvGpu::Sampled("half_area_in", tmpTex),
				VpvGpu::Storage("bands_ld3_out", slot.ld3Tex)
			};
			ok = runPass("td_v2_p1_cur_fine_down_track", hdrFine, Shaders::kPass1CurFineDown, dcf, 5, rectAllV, 10, fullGx, fullGy, 16, 16, shmemCurFineDown) &&
			     runPass("td_v2_p1_half_2d", hdrHalf, Shaders::kPass1Half2D, dh2d, 2, halfRectV, 4, halfGx, halfGy, 16, 16, shmemHalf2D);
		}

		if (ok)
		{
			slot.valid = true;
			return true;
		}
		slot.valid = false;
		slot.srcTex = nullptr;
		slot.seq = 0;
		return false;
	}

	bool TdV2GpuEngine::ComputeQualityEvidenceGpu(
		pl_gpu gpu,
		pl_dispatch dp,
		pl_tex curBandsTex,
		pl_tex prevWarpedBandsTex,
		pl_tex curCleanTex,
		pl_tex cellPriorTex,
		pl_tex motionVecTex,
		pl_tex motionMetaTex,
		pl_tex outQualityCellsTex,
		int w,
		int h,
		const ActiveRect& active,
		int sourceBits,
		AlignedSharpnessSummary* outSharpness,
		double* outMeanGridFreeStep,
		StandInRegistry* standIns)
	{
		if (!gpu || !dp || !curBandsTex || !curCleanTex || !cellPriorTex || !outQualityCellsTex ||
		    w <= 0 || h <= 0 || !(PeakCodeForBits(sourceBits) > 0.0))
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::GpuDispatchFailed, "ComputeQualityEvidenceGpu invalid inputs");
			return false;
		}
		if (ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);
		ownerGpu_ = gpu;
		const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
		const int cw = (w + cellPx - 1) / cellPx;
		const int ch = (h + cellPx - 1) / cellPx;
		const ActiveRect ar = active.Empty() ? ActiveRect::Full(w, h) : active.ClampedTo(w, h);
		if (ar.Empty() || outQualityCellsTex->params.w != cw || outQualityCellsTex->params.h != ch)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::GpuDispatchFailed, "ComputeQualityEvidenceGpu dimension mismatch");
			return false;
		}

		const LumaStaticPhysics& phys = GetLumaStaticPhysics();
		const double effTopSigma = ClampHBandTopSigma(cfg_.hBandTopSigma);
		const BandWhiteNoiseGains gains = (effTopSigma > 0.0) ? ComputeBandWhiteNoiseGains(effTopSigma) : phys.gains;
		const double depthScale = DepthScale(sourceBits);
		const double baseQuantVar = (depthScale * depthScale) / 12.0;

		const bool qeBilinearWarp = (cfg_.preset == Preset::RealTime && cfg_.enableBilinearHardwareWarp);
		const QualityEvHeaderKey qeKey{ w, h, cw, ch, cellPx, sourceBits, effTopSigma, qeBilinearWarp };
		if (!qualityEvHeaderCache_.valid || !(qualityEvHeaderCache_.key == qeKey))
		{
			qualityEvHeaderCache_.Clear();
			qualityEvHeaderCache_.valid = true;
			qualityEvHeaderCache_.key = qeKey;
			std::string& hdr = qualityEvHeaderCache_.hdr;
			hdr += VpvGpu::DefineInt("TD_W", w);
			hdr += VpvGpu::DefineInt("TD_H", h);
			hdr += VpvGpu::DefineInt("TD_CW", cw);
			hdr += VpvGpu::DefineInt("TD_CH", ch);
			hdr += VpvGpu::DefineInt("TD_CELL_PX", cellPx);
			hdr += VpvGpu::Define("TD_NUM_FLOOR", kEngineNumFloor);
			hdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
			hdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
			hdr += VpvGpu::Define("TD_MID_TEX_FLOOR", 2.0 * gains.mid * baseQuantVar);
			hdr += VpvGpu::Define("TD_ACT_TEX_FLOOR", 2.0 * (gains.mid + gains.fine) * baseQuantVar);
			hdr += VpvGpu::Define("TD_NATURAL_HM_RATIO", phys.naturalHM);
			hdr += VpvGpu::Define("TD_DEADZONE_STEP_SCALE", phys.deadZoneStepScale);
			if (qeBilinearWarp)
				hdr += VpvGpu::DefineInt("TD_BILINEAR_WARP", 1);
			hdr += Shaders::BuildFineTapHeader(effTopSigma);
			hdr += Shaders::kCoreHelpers;
			hdr += Shaders::kFineHpWarpGainHelpers;
			hdr += Shaders::kPassQualityEvidenceHeader;
		}
		const std::string& hdr = qualityEvHeaderCache_.hdr;

		const bool hasPrev = (prevWarpedBandsTex != nullptr && motionVecTex != nullptr && motionMetaTex != nullptr);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (!fmtRGBA32 || !EnsureDummySampledTex(gpu, fmtRGBA32))
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::GpuDispatchFailed, "ComputeQualityEvidenceGpu dummySampledTex alloc failed");
			return false;
		}
		float uAx0 = static_cast<float>(ar.x0), uAy0 = static_cast<float>(ar.y0);
		float uAx1 = static_cast<float>(ar.x1), uAy1 = static_cast<float>(ar.y1);
		float uHasPrev = hasPrev ? 1.0f : 0.0f;
		float uHalfLsb = static_cast<float>(kExactCopyHalfStep10Bit * depthScale);
		float uMinBandJump = static_cast<float>(1.5 * depthScale);
		float uMaxBandJump = static_cast<float>(PeakCodeForBits(sourceBits) / 16.0);

		// RED-BUG-3: Bind distinct 1x1 dummy textures when hasPrev == false (libplacebo forbids duplicate descriptor objects!).
		pl_shader_desc descs[7] = {
			VpvGpu::Sampled("cur_bands", curBandsTex),
			VpvGpu::Sampled("prev_bands", hasPrev ? prevWarpedBandsTex : dummySampledTex_[0]),
			VpvGpu::Sampled("cur_clean", curCleanTex),
			VpvGpu::Sampled("cell_prior", cellPriorTex),
			VpvGpu::Sampled("motion_vec", hasPrev ? motionVecTex : dummySampledTex_[1]),
			VpvGpu::Sampled("motion_meta", hasPrev ? motionMetaTex : dummySampledTex_[2]),
			VpvGpu::Storage("quality_cells", outQualityCellsTex)
		};
		pl_shader_var vars[8] = {
			VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
			VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
			VpvGpu::Var("u_has_prev_bands", &uHasPrev),
			VpvGpu::Var("u_half_lsb", &uHalfLsb),
			VpvGpu::Var("u_min_band_jump", &uMinBandJump),
			VpvGpu::Var("u_max_band_jump", &uMaxBandJump)
		};

		if (!VpvGpu::Pass(dp, "td_v2_quality_evidence", hdr, Shaders::kPassQualityEvidenceReduce,
		                  descs, 7, vars, 8, cw, ch, 8u * 256u * sizeof(float), 16, 16))
			return false;

		if (outSharpness != nullptr || outMeanGridFreeStep != nullptr)
		{
			scratchFloatBuf_.assign(static_cast<size_t>(cw) * static_cast<size_t>(ch) * 4u, 0.0f);
			if (!Detail::DownloadFloats(gpu, outQualityCellsTex, scratchFloatBuf_.data()))
				return false;
			const std::vector<float>& buf = scratchFloatBuf_;
			std::vector<double> logRatios;
			std::vector<double> cellSteps;
			cellSteps.reserve(static_cast<size_t>(cw) * static_cast<size_t>(ch));
			for (size_t i = 0; i < static_cast<size_t>(cw) * static_cast<size_t>(ch); ++i)
			{
				const double eCur = buf[i * 4u + 0u];
				const double ePrv = buf[i * 4u + 1u];
				const double stp = buf[i * 4u + 2u];
				const int fl = static_cast<int>(std::lround(buf[i * 4u + 3u]));
				if ((fl & 4) != 0)
				{
					if (standIns != nullptr)
						standIns->Engage(StandInKind::NonFiniteClosure, "ComputeQualityEvidenceGpu non-finite cell");
					continue;
				}
				if (std::isfinite(stp) && stp >= 0.0)
					cellSteps.push_back(stp);
				if ((fl & 1) != 0 && eCur > kEngineNumFloor && ePrv > kEngineNumFloor)
				{
					const double lr = std::log(eCur / ePrv);
					if (std::isfinite(lr))
						logRatios.push_back(lr);
				}
			}
			// UPG-HIGH-4: Use exact RobustStats::Median matching CPU TdV2NonBlockStepEstimator::Measure!
			if (outMeanGridFreeStep != nullptr)
				*outMeanGridFreeStep = !cellSteps.empty()
					? RobustStats::Median(cellSteps, RobustStats::MedianRule::MeanOfMiddle)
					: 0.0;
			if (outSharpness != nullptr)
			{
				AlignedSharpnessSummary sum;
				sum.trustedCellCount = logRatios.size();
				if (!logRatios.empty())
				{
					sum.relativeSharpnessR = RobustStats::Median(logRatios, RobustStats::MedianRule::MeanOfMiddle);
					sum.valid = std::isfinite(sum.relativeSharpnessR);
				}
				*outSharpness = sum;
			}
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
			&privDeltaScratch_, &privDeltaOutScratch_,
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
		const size_t n = plane.v.size();
		const size_t stride = (std::max<size_t>)(1u, n / 64u);
		anchorSampleSig_.reserve(65u);
		for (size_t i = 0; i < n; i += stride)
			anchorSampleSig_.push_back(plane.v[i]);
		anchorSampleW_ = plane.w;
		anchorSampleH_ = plane.h;
		hasAnchorSampleSig_ = !anchorSampleSig_.empty();
	}

	bool TdV2GpuEngine::MatchesAnchorSampleSig(const TdV2Plane& plane) const
	{
		if (!hasAnchorSampleSig_ || plane.Empty() || plane.w != anchorSampleW_ || plane.h != anchorSampleH_)
			return false;
		const size_t n = plane.v.size();
		const size_t stride = (std::max<size_t>)(1u, n / 64u);
		size_t idx = 0;
		for (size_t i = 0; i < n && idx < anchorSampleSig_.size(); i += stride, ++idx)
		{
			if (!(std::fabs(plane.v[i] - anchorSampleSig_[idx]) <= 1e-6))
				return false;
		}
		return idx == anchorSampleSig_.size();
	}

} // namespace Gpu
} // namespace TdV2
