// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectHostConnection.h>

#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/GpuAttributionPl.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/SourceRingFeed.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/drive/led_measure/NativeCopyReadback.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectFallbacks.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectSettings.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectSharedCamera.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/grain_split/P10gCpu.h>
#include <VP-V/modules/repair/grain_split/P10gFacts.h>
#include <DebugLog.h>
#include <libplacebo/d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace FastObjects
{
	// Non-blocking GPU -> CPU readback helper for production kP10gGrainLevel (AcquireForm::Gpu, RGBA32F channel .r = N_b).
	// Uses shared LedDrive::NativeCopyReadback (CopyFormat::R32F) with zero private D3D11 texture creation here.
	struct FastObjectHostConnection::P10gGpuReader
	{
		static constexpr int kReadbackSlots = 4;
		static constexpr size_t kCacheSlots = 6u;

		struct PendingSlot
		{
			bool busy = false;
			uint64_t seq = 0;
			uint64_t resyncGen = 0;
			int gridW = 0;
			int gridH = 0;
			int sourceBits = 10;
			double blockSrcPx = 16.0;
			int originSrcX = 0;
			int originSrcY = 0;
		};

		struct CachedMap
		{
			bool valid = false;
			uint64_t seq = 0;
			uint64_t resyncGen = 0;
			int gridW = 0;
			int gridH = 0;
			int sourceBits = 10;
			double blockSrcPx = 16.0;
			int originSrcX = 0;
			int originSrcY = 0;
			std::vector<float> varNorm;
		};

		struct InFlightOriginEntry
		{
			uint64_t submissionToken = 0;
			double originSrcX = 0.0;
			double originSrcY = 0.0;
		};

		LedDrive::NativeCopyReadback readback;
		pl_gpu boundGpu = nullptr;
		int rbW = 0;
		int rbH = 0;
		PendingSlot pending[kReadbackSlots];
		int nextSlot = 0;
		CachedMap cache[kCacheSlots];
		size_t nextCache = 0;
		InFlightOriginEntry inFlightOrigins[kInFlightSlots];
		size_t nextOriginSlot = 0;
		std::vector<float> scratchNb;
		uint64_t pendingDroppedOnReinit = 0;
		uint64_t readbackCreateFailures = 0;
		uint64_t readbackStartFailures = 0;
		uint64_t readbackDrainFailures = 0;

		void SetInFlightOrigin(uint64_t token, double ox, double oy)
		{
			if (token == 0u)
				return;
			for (InFlightOriginEntry& e : inFlightOrigins)
			{
				if (e.submissionToken == token)
				{
					e.originSrcX = ox;
					e.originSrcY = oy;
					return;
				}
			}
			InFlightOriginEntry& dst = inFlightOrigins[nextOriginSlot % kInFlightSlots];
			nextOriginSlot = (nextOriginSlot + 1u) % kInFlightSlots;
			dst.submissionToken = token;
			dst.originSrcX = ox;
			dst.originSrcY = oy;
		}

		void GetInFlightOrigin(uint64_t token, double& outOx, double& outOy) const
		{
			outOx = 0.0;
			outOy = 0.0;
			if (token == 0u)
				return;
			for (const InFlightOriginEntry& e : inFlightOrigins)
			{
				if (e.submissionToken == token)
				{
					outOx = e.originSrcX;
					outOy = e.originSrcY;
					return;
				}
			}
		}

		size_t AllocatedBytes() const
		{
			return static_cast<size_t>(readback.AllocatedBytes());
		}

		void ClearCache()
		{
			for (CachedMap& c : cache)
			{
				c.valid = false;
				c.seq = 0;
				c.varNorm.clear();
			}
			for (PendingSlot& p : pending)
				p.busy = false;
			for (InFlightOriginEntry& e : inFlightOrigins)
				e = InFlightOriginEntry{};
			nextOriginSlot = 0;
		}

		void AbandonDevice()
		{
			readback.AbandonDevice();
			boundGpu = nullptr;
			rbW = 0;
			rbH = 0;
			for (PendingSlot& p : pending)
				p.busy = false;
			for (CachedMap& c : cache)
			{
				c.valid = false;
				c.seq = 0;
				c.varNorm.clear();
				c.varNorm.shrink_to_fit();
			}
			for (InFlightOriginEntry& e : inFlightOrigins)
				e = InFlightOriginEntry{};
			nextOriginSlot = 0;
			scratchNb.clear();
			scratchNb.shrink_to_fit();
		}

		void Release()
		{
			readback.Release();
			boundGpu = nullptr;
			rbW = 0;
			rbH = 0;
			for (PendingSlot& p : pending)
				p.busy = false;
			for (CachedMap& c : cache)
			{
				c.valid = false;
				c.seq = 0;
				c.varNorm.clear();
				c.varNorm.shrink_to_fit();
			}
			for (InFlightOriginEntry& e : inFlightOrigins)
				e = InFlightOriginEntry{};
			nextOriginSlot = 0;
			scratchNb.clear();
			scratchNb.shrink_to_fit();
		}

		const CachedMap* FindCached(uint64_t seq, uint64_t resyncGen) const
		{
			if (seq == 0u)
				return nullptr;
			for (const CachedMap& c : cache)
			{
				if (c.valid && c.seq == seq && c.resyncGen == resyncGen && !c.varNorm.empty())
					return &c;
			}
			return nullptr;
		}

		const PendingSlot* FindPending(uint64_t seq, uint64_t resyncGen) const
		{
			for (const PendingSlot& p : pending)
			{
				if (p.busy && p.seq == seq && p.resyncGen == resyncGen)
					return &p;
			}
			return nullptr;
		}

		bool IsPending(uint64_t seq, uint64_t resyncGen) const
		{
			return FindPending(seq, resyncGen) != nullptr;
		}

		void StoreNormalized(uint64_t seq, uint64_t resyncGen, int gw, int gh, int bits, double blockPx,
			int originX, int originY, const float* nbCodesSq)
		{
			if (seq == 0u || gw <= 0 || gh <= 0 || nbCodesSq == nullptr)
				return;
			CachedMap* dst = nullptr;
			for (CachedMap& c : cache)
			{
				if (c.valid && c.seq == seq)
				{
					dst = &c;
					break;
				}
			}
			if (dst == nullptr)
			{
				dst = &cache[nextCache % kCacheSlots];
				nextCache = (nextCache + 1u) % kCacheSlots;
			}
			const int clampedBits = (bits >= 8 && bits <= 16) ? bits : 10;
			const size_t n = static_cast<size_t>(gw) * static_cast<size_t>(gh);
			dst->varNorm.resize(n);
			for (size_t i = 0; i < n; ++i)
			{
				const double v = NormalizeP10gVarianceForStageA(static_cast<double>(nbCodesSq[i]), clampedBits, 2.0);
				dst->varNorm[i] = static_cast<float>(v);
			}
			dst->seq = seq;
			dst->resyncGen = resyncGen;
			dst->gridW = gw;
			dst->gridH = gh;
			dst->sourceBits = clampedBits;
			dst->blockSrcPx = (blockPx > 0.0) ? blockPx : 16.0;
			dst->originSrcX = (std::max)(0, originX);
			dst->originSrcY = (std::max)(0, originY);
			dst->valid = true;
		}

		void DrainReady()
		{
			if (!readback.Active())
				return;
			for (int i = 0; i < kReadbackSlots; ++i)
			{
				if (!pending[i].busy)
					continue;
				const LedDrive::ReadState st = readback.Poll(i);
				if (st == LedDrive::ReadState::Pending)
					continue;
				if (st == LedDrive::ReadState::Ready)
				{
					const size_t n = static_cast<size_t>(pending[i].gridW) * static_cast<size_t>(pending[i].gridH);
					if (n > 0u && readback.Width() == pending[i].gridW && readback.Height() == pending[i].gridH)
					{
						scratchNb.resize(n);
						if (readback.Read(i, scratchNb.data()))
						{
							StoreNormalized(pending[i].seq, pending[i].resyncGen, pending[i].gridW, pending[i].gridH,
								pending[i].sourceBits, pending[i].blockSrcPx,
								pending[i].originSrcX, pending[i].originSrcY, scratchNb.data());
						}
						else
						{
							++readbackDrainFailures;
						}
					}
					else
					{
						++readbackDrainFailures;
						readback.Discard(i);
					}
				}
				else if (st == LedDrive::ReadState::Failed)
				{
					++readbackDrainFailures;
				}
				pending[i].busy = false;
			}
		}

		// Attempts to acquire kP10gGrainLevel (AcquireForm::Gpu) for `seq` and queue a non-blocking R32F readback.
		// Returns true when kP10gGrainLevel GPU exists for `seq` (already cached, already queued, or newly queued).
		bool QueueGpu(pl_log log, pl_gpu gpu, VpSkeleton::SkeletonMemo* memo, uint64_t seq, uint64_t resyncGen,
			int defaultBits, int& outGridW, int& outGridH, int& outBits, double& outBlockPx,
			int* outOriginSrcX = nullptr, int* outOriginSrcY = nullptr)
		{
			outGridW = 0;
			outGridH = 0;
			outBits = defaultBits;
			outBlockPx = 16.0;
			if (outOriginSrcX) *outOriginSrcX = 0;
			if (outOriginSrcY) *outOriginSrcY = 0;
			if (gpu == nullptr || memo == nullptr || seq == 0u)
				return false;
			if (const CachedMap* hit = FindCached(seq, resyncGen))
			{
				outGridW = hit->gridW;
				outGridH = hit->gridH;
				outBits = hit->sourceBits;
				outBlockPx = hit->blockSrcPx;
				if (outOriginSrcX) *outOriginSrcX = hit->originSrcX;
				if (outOriginSrcY) *outOriginSrcY = hit->originSrcY;
				return true;
			}
			// Check in-flight readback BEFORE memo->Acquire so frame-scoped products
			// (grain.level / grain.split / U1) are not re-executed on frame N+1 after OnSeal eviction.
			if (boundGpu == gpu && readback.Active())
			{
				if (const PendingSlot* pend = FindPending(seq, resyncGen))
				{
					outGridW = pend->gridW;
					outGridH = pend->gridH;
					outBits = pend->sourceBits;
					outBlockPx = pend->blockSrcPx;
					if (outOriginSrcX) *outOriginSrcX = pend->originSrcX;
					if (outOriginSrcY) *outOriginSrcY = pend->originSrcY;
					return true;
				}
			}

			const VpSkeleton::AcquireResult r = memo->Acquire(
				VpSkeleton::kP10gGrainLevel, seq, VpSkeleton::AcquireForm::Gpu);
			if (!r.Ok() || r.gpu.resource == nullptr)
				return false;

			const pl_tex tex = static_cast<pl_tex>(r.gpu.resource);
			if (tex->params.w <= 0 || tex->params.h <= 0)
				return false;

			const GrainSplit::LevelGpu::P10gFacts* facts = GrainSplit::LevelGpu::FactsOf(r);
			const int bits = (facts != nullptr && facts->sourceBits >= 8 && facts->sourceBits <= 16)
				? facts->sourceBits : ((defaultBits >= 8 && defaultBits <= 16) ? defaultBits : 10);
			const double blockPx = (facts != nullptr && facts->blockPx > 0) ? static_cast<double>(facts->blockPx) : 16.0;
			const int originX = (facts != nullptr && facts->originPx[0] > 0) ? facts->originPx[0] : 0;
			const int originY = (facts != nullptr && facts->originPx[1] > 0) ? facts->originPx[1] : 0;
			const int gw = tex->params.w;
			const int gh = tex->params.h;

			outGridW = gw;
			outGridH = gh;
			outBits = bits;
			outBlockPx = blockPx;
			if (outOriginSrcX) *outOriginSrcX = originX;
			if (outOriginSrcY) *outOriginSrcY = originY;

			if (boundGpu != gpu || rbW != gw || rbH != gh || !readback.Active())
			{
				const bool gpuChanged = (boundGpu != nullptr && boundGpu != gpu);
				const bool dimsChanged = (rbW != gw || rbH != gh);
				if (gpuChanged)
					readback.AbandonDevice();
				if (gpuChanged || dimsChanged)
				{
					for (CachedMap& c : cache)
					{
						c.valid = false;
						c.seq = 0;
						c.varNorm.clear();
					}
				}
				uint64_t dropped = 0;
				for (PendingSlot& p : pending)
				{
					if (p.busy)
						++dropped;
					p.busy = false;
				}
				if (dropped > 0u)
				{
					pendingDroppedOnReinit += dropped;
					DebugLog::Log(
						"FastObjects P10gGpuReader: dropped %llu pending readback slot(s) on reinit (%dx%d -> %dx%d, gpuChanged=%d)",
						static_cast<unsigned long long>(dropped), rbW, rbH, gw, gh, gpuChanged ? 1 : 0);
				}
				if (!readback.Create(log, gpu, kReadbackSlots, gw, gh, 1, LedDrive::CopyFormat::R32F))
				{
					++readbackCreateFailures;
					DebugLog::Log(
						"FastObjects P10gGpuReader: NativeCopyReadback::Create failed (%dx%d, R32F)",
						gw, gh);
					boundGpu = nullptr;
					rbW = rbH = 0;
					return false;
				}
				boundGpu = gpu;
				rbW = gw;
				rbH = gh;
			}

			int chosen = -1;
			for (int k = 0; k < kReadbackSlots; ++k)
			{
				const int idx = (nextSlot + k) % kReadbackSlots;
				if (!pending[idx].busy)
				{
					chosen = idx;
					break;
				}
			}
			if (chosen < 0)
			{
				DrainReady();
				for (int k = 0; k < kReadbackSlots; ++k)
				{
					const int idx = (nextSlot + k) % kReadbackSlots;
					if (!pending[idx].busy)
					{
						chosen = idx;
						break;
					}
				}
			}
			if (chosen < 0)
				return true;   // GPU product exists, ring temporarily saturated; keep existing slots intact

			if (!readback.Start(chosen, tex, nullptr))
			{
				++readbackStartFailures;
				DebugLog::Log(
					"FastObjects P10gGpuReader: NativeCopyReadback::Start failed (slot=%d, %dx%d)",
					chosen, gw, gh);
				return false;
			}
			(void)readback.FlushPending();
			pending[chosen].busy = true;
			pending[chosen].seq = seq;
			pending[chosen].resyncGen = resyncGen;
			pending[chosen].gridW = gw;
			pending[chosen].gridH = gh;
			pending[chosen].sourceBits = bits;
			pending[chosen].blockSrcPx = blockPx;
			pending[chosen].originSrcX = originX;
			pending[chosen].originSrcY = originY;
			nextSlot = (chosen + 1) % kReadbackSlots;
			DrainReady();
			return true;
		}
	};

	struct FastObjectHostConnection::P13ChromaBridge
	{
		pl_gpu boundGpu = nullptr;
		pl_dispatch dispatch = nullptr;
		ID3D11Texture2D* rawTargets[FastObjectGpuUploader::kChromaRingSlots] = {};
		pl_tex wrappedTargets[FastObjectGpuUploader::kChromaRingSlots] = {};
		int nextEvictSlot = 0;

		void AbandonDevice()
		{
			for (int i = 0; i < FastObjectGpuUploader::kChromaRingSlots; ++i)
			{
				rawTargets[i] = nullptr;
				wrappedTargets[i] = nullptr;
			}
			nextEvictSlot = 0;
			dispatch = nullptr;
			boundGpu = nullptr;
		}

		void ClearWrappedTargets()
		{
			for (int i = 0; i < FastObjectGpuUploader::kChromaRingSlots; ++i)
			{
				if (wrappedTargets[i] != nullptr && boundGpu != nullptr)
					pl_tex_destroy(boundGpu, &wrappedTargets[i]);
				else
					wrappedTargets[i] = nullptr;
				rawTargets[i] = nullptr;
			}
			nextEvictSlot = 0;
		}

		void Release()
		{
			ClearWrappedTargets();
			if (dispatch != nullptr)
				pl_dispatch_destroy(&dispatch);
			boundGpu = nullptr;
		}

		pl_tex WrapRingTexture(pl_gpu gpu, ID3D11Texture2D* dstD3dTex)
		{
			if (gpu == nullptr || dstD3dTex == nullptr)
				return nullptr;
			D3D11_TEXTURE2D_DESC dstDesc{};
			dstD3dTex->GetDesc(&dstDesc);
			for (int i = 0; i < FastObjectGpuUploader::kChromaRingSlots; ++i)
			{
				if (rawTargets[i] == dstD3dTex && wrappedTargets[i] != nullptr)
				{
					if ((boundGpu == nullptr || boundGpu == gpu) &&
						wrappedTargets[i]->params.w == static_cast<int>(dstDesc.Width) &&
						wrappedTargets[i]->params.h == static_cast<int>(dstDesc.Height))
					{
						return wrappedTargets[i];
					}
					if (boundGpu == nullptr || boundGpu == gpu)
						pl_tex_destroy(gpu, &wrappedTargets[i]);
					else
						wrappedTargets[i] = nullptr;
					rawTargets[i] = nullptr;
					break;
				}
			}
			int slot = -1;
			for (int i = 0; i < FastObjectGpuUploader::kChromaRingSlots; ++i)
			{
				if (wrappedTargets[i] == nullptr)
				{
					slot = i;
					break;
				}
			}
			if (slot < 0)
			{
				slot = nextEvictSlot;
				nextEvictSlot = (nextEvictSlot + 1) % FastObjectGpuUploader::kChromaRingSlots;
				if (boundGpu == nullptr || boundGpu == gpu)
					pl_tex_destroy(gpu, &wrappedTargets[slot]);
				else
					wrappedTargets[slot] = nullptr;
				rawTargets[slot] = nullptr;
			}
			pl_d3d11_wrap_params wp{};
			wp.tex = dstD3dTex;
			pl_tex wrapped = pl_d3d11_wrap(gpu, &wp);
			if (wrapped == nullptr)
				return nullptr;
			rawTargets[slot] = dstD3dTex;
			wrappedTargets[slot] = wrapped;
			return wrapped;
		}

		bool CopyPlChromaToTarget(
			pl_log log,
			pl_gpu gpu,
			pl_tex srcPlaneA,
			pl_tex srcPlaneB,
			const Vpv::Capture::SourcePlaneSet* facts,
			int dstW,
			int dstH,
			ID3D11Texture2D* dstD3dTex,
			float& outNeutral)
		{
			if (gpu == nullptr || srcPlaneA == nullptr || dstD3dTex == nullptr || dstW <= 0 || dstH <= 0)
				return false;
			if (facts != nullptr && facts->repr.sys == PL_COLOR_SYSTEM_DOLBYVISION)
				return false;
			if (pl_d3d11_get(gpu) == nullptr)
				return false;
			if (boundGpu != gpu)
			{
				if (boundGpu != nullptr)
					AbandonDevice();
				dispatch = pl_dispatch_create(log, gpu);
				GpuAttribution::Watch(dispatch, "fast_objects");
				if (dispatch == nullptr)
					return false;
				boundGpu = gpu;
			}
			pl_tex target = WrapRingTexture(gpu, dstD3dTex);
			if (target == nullptr || !target->params.renderable)
				return false;

			const int numCompsA = (srcPlaneA->params.format != nullptr) ? srcPlaneA->params.format->num_components : 0;
			const bool twoPlanar = (numCompsA == 1 && srcPlaneB != nullptr);
			if (numCompsA < 2 && !twoPlanar)
				return false;

			const int sampleBits = (facts != nullptr && facts->repr.bits.sample_depth > 0)
				? facts->repr.bits.sample_depth
				: ((srcPlaneA->params.format != nullptr && srcPlaneA->params.format->component_depth[0] > 0)
					? srcPlaneA->params.format->component_depth[0]
					: 16);
			const int colorBits = (facts != nullptr && facts->repr.bits.color_depth > 0)
				? facts->repr.bits.color_depth
				: sampleBits;
			const int bitShift = (facts != nullptr && facts->repr.bits.bit_shift >= 0)
				? facts->repr.bits.bit_shift
				: 0;
			float bitScale = 1.0f;
			if (sampleBits > 8 && colorBits > 0 && colorBits + bitShift < sampleBits)
				bitScale = static_cast<float>(1u << (sampleBits - colorBits - bitShift));

			outNeutral = (sampleBits <= 8) ? (128.0f / 255.0f) : (32768.0f / 65535.0f);
			const bool swapOrder = (!twoPlanar && facts != nullptr &&
				facts->componentMapping[1][0] == 2 && facts->componentMapping[1][1] == 1);
			const bool sameRes = (srcPlaneA->params.w == dstW && srcPlaneA->params.h == dstH &&
				(!twoPlanar || (srcPlaneB->params.w == dstW && srcPlaneB->params.h == dstH)));
			const enum pl_tex_sample_mode sampleMode = (sameRes ||
				srcPlaneA->params.format == nullptr ||
				(srcPlaneA->params.format->caps & PL_FMT_CAP_LINEAR) == 0)
				? PL_TEX_SAMPLE_NEAREST
				: PL_TEX_SAMPLE_LINEAR;

			pl_shader_desc descs[2]{};
			descs[0].desc.name = "fo_uv_a";
			descs[0].desc.type = PL_DESC_SAMPLED_TEX;
			descs[0].binding.object = srcPlaneA;
			descs[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
			descs[0].binding.sample_mode = sampleMode;
			if (twoPlanar)
			{
				descs[1].desc.name = "fo_uv_b";
				descs[1].desc.type = PL_DESC_SAMPLED_TEX;
				descs[1].binding.object = srcPlaneB;
				descs[1].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
				descs[1].binding.sample_mode = sampleMode;
			}

			const float invDst[2] = { 1.0f / static_cast<float>(dstW), 1.0f / static_cast<float>(dstH) };
			const float scaleVal = bitScale;
			const float swapVal = swapOrder ? 1.0f : 0.0f;
			const pl_shader_var vars[3] = {
				{ pl_var_vec2("fo_inv_dst"), invDst, true },
				{ pl_var_float("fo_scale"), &scaleVal, true },
				{ pl_var_float("fo_swap"), &swapVal, true }
			};

			static const char* const kPackedBody =
				"vec2 uv = gl_FragCoord.xy * fo_inv_dst;\n"
				"vec2 c = texture(fo_uv_a, uv).rg;\n"
				"if (fo_swap > 0.5) c = c.gr;\n"
				"color = vec4(clamp(c * fo_scale, 0.0, 1.0), 0.0, 1.0);\n";
			static const char* const kPlanarBody =
				"vec2 uv = gl_FragCoord.xy * fo_inv_dst;\n"
				"vec2 c = vec2(texture(fo_uv_a, uv).r, texture(fo_uv_b, uv).r);\n"
				"color = vec4(clamp(c * fo_scale, 0.0, 1.0), 0.0, 1.0);\n";

			const VpvGpu::PassStatus st = VpvGpu::Detail::PassFragmentRaw(
				dispatch, target, "fast_objects P13 chroma pack", nullptr,
				twoPlanar ? kPlanarBody : kPackedBody,
				descs, twoPlanar ? 2 : 1, vars, 3);
			if (st != VpvGpu::PassStatus::Ok)
				return false;
			pl_gpu_flush(gpu);
			return true;
		}
	};

	namespace
	{
		// Acquires shared P9 smoothed camera (preferred) + P7 block data (required for P7 Dormant scout & P8 guard mask).
		// Returns true when a valid record matching `seqTo` was decoded from either P9 or P7.
		bool AcquireSharedCameraRecord(VpSkeleton::SkeletonMemo* memo, uint64_t seqTo, CameraModel::CameraMotion& outRec)
		{
			outRec = CameraModel::CameraMotion{};
			if (memo == nullptr || seqTo == 0u)
				return false;

			bool haveP7 = false;
			CameraModel::CameraMotion p7Rec;
			{
				VpSkeleton::AcquireResult r7 = memo->TryReadPublishedCpu(VpSkeleton::kP7CameraFit, seqTo);
				if (!r7.Ok() &&
					!memo->Released(seqTo) &&
					!memo->AheadOfSeal(seqTo) &&
					memo->HasOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu))
				{
					r7 = memo->Acquire(VpSkeleton::kP7CameraFit, seqTo, VpSkeleton::AcquireForm::Cpu);
				}
				if (r7.Ok() && r7.cpu != nullptr && r7.cpuBytes > 0u)
					haveP7 = CameraLink::DecodeRecordPod(r7.cpu, r7.cpuBytes, p7Rec, /*withBlocks=*/true);
			}

			bool haveP9 = false;
			CameraModel::CameraMotion p9Rec;
			{
				VpSkeleton::AcquireResult r9 = memo->TryReadPublishedCpu(VpSkeleton::kP9CameraSmoothed, seqTo);
				if (!r9.Ok() &&
					!memo->Released(seqTo) &&
					!memo->AheadOfSeal(seqTo) &&
					memo->HasOwnerFill(VpSkeleton::kP9CameraSmoothed, VpSkeleton::AcquireForm::Cpu) &&
					(haveP7 || memo->HasOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu)))
				{
					r9 = memo->Acquire(VpSkeleton::kP9CameraSmoothed, seqTo, VpSkeleton::AcquireForm::Cpu);
				}
				if (r9.Ok() && r9.cpu != nullptr && r9.cpuBytes > 0u)
					haveP9 = CameraLink::DecodeSmoothedPod(r9.cpu, r9.cpuBytes, p9Rec);
			}

			if (haveP9 && p9Rec.valid && CameraLink::Usable(p9Rec))
			{
				outRec = p9Rec;
				if (p9Rec.smoothed && p9Rec.smoothedParams.type != CameraModel::ModelType::None)
					outRec.params = p9Rec.smoothedParams;
				if (haveP7 && p7Rec.pairFrom == outRec.pairFrom && p7Rec.pairTo == outRec.pairTo && p7Rec.blocks)
					outRec.blocks = p7Rec.blocks;
				return true;
			}
			if (haveP7)
			{
				outRec = p7Rec;
				return true;
			}
			if (haveP9)
			{
				outRec = p9Rec;
				return true;
			}
			return false;
		}

		// Acquires shared kP10gGrainLevel CPU form (when published) and normalizes full-res N_b (codes^2)
		// to Stage A half-luma [0, 1]^2 float variance (0.25x box-average variance scale at sourceScale == 2).
		bool AcquireSharedGrainVarianceCpu(VpSkeleton::SkeletonMemo* memo, uint64_t seq, int srcW, int srcH,
			const CameraModel::Rect& picture, int sourceBits, double sourceScale,
			std::vector<float>& outVar, int& outGridW, int& outGridH,
			double& outBlockSrcPx, int& outOriginSrcX, int& outOriginSrcY)
		{
			outVar.clear();
			outGridW = 0;
			outGridH = 0;
			outBlockSrcPx = 16.0;
			outOriginSrcX = 0;
			outOriginSrcY = 0;
			if (memo == nullptr || seq == 0u || srcW <= 0 || srcH <= 0)
				return false;
			int gw = 0, gh = 0, blockPx = 16, originX = 0, originY = 0;
			DeriveP10gCpuGridForPicture(srcW, srcH, picture, gw, gh, blockPx, originX, originY);
			const size_t nb = static_cast<size_t>(gw) * static_cast<size_t>(gh);
			if (nb == 0u)
				return false;

			std::vector<double> nbVal, retained, gate, rho1;
			std::string why;
			if (!GrainSplit::LevelCpu::Acquire(memo, seq, nb, nbVal, retained, gate, rho1, why))
			{
				// Fallback if a full-plane uncropped CPU kP10gGrainLevel payload was published alongside a scene crop rect.
				int fullGw = 0, fullGh = 0, fullBlockPx = 16, fullOx = 0, fullOy = 0;
				DeriveP10gCpuGridForPicture(srcW, srcH, CameraModel::Rect{}, fullGw, fullGh, fullBlockPx, fullOx, fullOy);
				const size_t fullNb = static_cast<size_t>(fullGw) * static_cast<size_t>(fullGh);
				if (fullNb == 0u || fullNb == nb ||
					!GrainSplit::LevelCpu::Acquire(memo, seq, fullNb, nbVal, retained, gate, rho1, why))
				{
					return false;
				}
				gw = fullGw;
				gh = fullGh;
				blockPx = fullBlockPx;
				originX = 0;
				originY = 0;
			}

			const size_t count = nbVal.size();
			outVar.resize(count);
			for (size_t i = 0; i < count; ++i)
			{
				const double v = NormalizeP10gVarianceForStageA(nbVal[i], sourceBits, sourceScale);
				outVar[i] = static_cast<float>(v);
			}
			outGridW = gw;
			outGridH = gh;
			outBlockSrcPx = static_cast<double>(blockPx);
			outOriginSrcX = originX;
			outOriginSrcY = originY;
			return true;
		}

		// Evaluates shared U7 CutFadeJudge::FadeFit over a Skeleton SceneFacts pair (16-bit P4 codes -> 8-bit U7 domain).
		// With invertDirection=false (prev -> cur): returns gain/offset such that (Y_prev - offset) / gain ~= Y_cur.
		// With invertDirection=true  (cur -> next): swaps A/B so (Y_next - offset) / gain ~= Y_cur.
		VpUnit::CutFadeJudge::FadeOut SharedU7FadeFit(const Vpv::Skeleton::SceneFacts& sf, bool invertDirection = false)
		{
			VpUnit::CutFadeJudge::FadeOut out;
			if (!sf.valid || !sf.fade || sf.prevSpread == 0u || sf.curSpread == 0u)
				return out;
			const double invEightBit = 1.0 / VpUnit::CutFadeJudge::kP4CodesPerEightBit;
			const float mPrev = static_cast<float>(static_cast<double>(sf.prevMean) * invEightBit);
			const float mCur = static_cast<float>(static_cast<double>(sf.curMean) * invEightBit);
			const float sPrev = static_cast<float>(static_cast<double>(sf.prevSpread) * invEightBit);
			const float sCur = static_cast<float>(static_cast<double>(sf.curSpread) * invEightBit);
			VpUnit::CutFadeJudge::FadeIn in;
			in.meanA = invertDirection ? mCur : mPrev;
			in.meanB = invertDirection ? mPrev : mCur;
			in.spreadA = invertDirection ? sCur : sPrev;
			in.spreadB = invertDirection ? sPrev : sCur;
			in.previousStep = in.meanB - in.meanA;
			VpUnit::CutFadeJudge::FadeParams params;
			params.u7FadeConfirmed = true;
			out = VpUnit::CutFadeJudge::FadeFit(in, params);
			if (!out.fading || !std::isfinite(out.gain) || !std::isfinite(out.offset) || !(out.gain > 0.0f))
				return VpUnit::CutFadeJudge::FadeOut{};
			return out;
		}

		// Maps shared U7 CutFadeJudge::FadeOut (8-bit code scale) onto ResidualInput's [0, 1] luma fade fields.
		// CutFadeJudge::FadeFit gives Y_prev ~= gain * Y_cur + offset (in 8-bit codes), so inverting to ResidualInput's
		// (sample_other - offset) / gain yields scale = 1 / gain and normalized offset.
		void ApplyU7FadeToResidual(const VpUnit::CutFadeJudge::FadeOut& prevFit,
			const VpUnit::CutFadeJudge::FadeOut& nextFit, ResidualInput& io)
		{
			constexpr double kInvU8Scale = 1.0 / 255.0;
			const bool prevOk = prevFit.fading && std::isfinite(prevFit.gain) && prevFit.gain > 0.0f && std::isfinite(prevFit.offset);
			const bool nextOk = nextFit.fading && std::isfinite(nextFit.gain) && nextFit.gain > 0.0f && std::isfinite(nextFit.offset);
			io.SetFadeNormalization(
				prevOk, prevOk ? static_cast<double>(prevFit.gain) : 1.0, prevOk ? static_cast<double>(prevFit.offset) * kInvU8Scale : 0.0,
				nextOk, nextOk ? static_cast<double>(nextFit.gain) : 1.0, nextOk ? static_cast<double>(nextFit.offset) * kInvU8Scale : 0.0);
		}
	}

	// Zero-copy D3D11 SRV extractor over shared Skeleton GPU products (kP1HalfLuma, kP13SourceRing, kP10cGrainSplitChroma).
	// Discovers the exact ID3D11Resource* field offset inside libplacebo's pl_tex_d3d11 once per (device, pl_gpu) using pure
	// pointer equality against a sanctioned 1x1 probe texture (zero unknown pointer dereferences, zero private frame textures).
	struct FastObjectHostConnection::ZeroCopySrvBridge
	{
		struct SrvCacheEntry
		{
			ID3D11Texture2D* tex = nullptr;
			int components = 0;
			ID3D11ShaderResourceView* srv = nullptr;
		};

		ID3D11Device* boundDevice = nullptr;
		pl_gpu boundGpu = nullptr;
		size_t plTexResOffset = 0u;
		bool offsetProbed = false;
		bool offsetValid = false;
		bool p1GpuDefaultUnsupported = false;
		static constexpr size_t kSrvCacheCap = 12u;
		SrvCacheEntry srvCache[kSrvCacheCap];
		size_t nextCacheSlot = 0u;

		~ZeroCopySrvBridge()
		{
			Clear();
		}

		void Clear()
		{
			for (size_t i = 0; i < kSrvCacheCap; ++i)
			{
				if (srvCache[i].srv != nullptr)
				{
					srvCache[i].srv->Release();
					srvCache[i].srv = nullptr;
				}
				srvCache[i].tex = nullptr;
				srvCache[i].components = 0;
			}
			nextCacheSlot = 0u;
			boundDevice = nullptr;
			boundGpu = nullptr;
			plTexResOffset = 0u;
			offsetProbed = false;
			offsetValid = false;
			p1GpuDefaultUnsupported = false;
		}

		bool EnsureProbed(ID3D11Device* dev, pl_gpu gpu)
		{
			if (!dev || !gpu)
				return false;
			if (boundDevice != dev || boundGpu != gpu)
			{
				Clear();
				boundDevice = dev;
				boundGpu = gpu;
			}
			if (offsetProbed)
				return offsetValid;
			offsetProbed = true;

			ID3D11Texture2D* probeTex = nullptr;
			if (!FastObjectGpu::CreateProbeTexture1x1(dev, probeTex) || !probeTex)
				return false;
			ID3D11Resource* probeRes = nullptr;
			(void)probeTex->QueryInterface(__uuidof(ID3D11Resource), reinterpret_cast<void**>(&probeRes));

			pl_d3d11_wrap_params wp{};
			wp.tex = probeRes ? probeRes : static_cast<ID3D11Resource*>(probeTex);
			pl_tex wrapped = pl_d3d11_wrap(gpu, &wp);
			if (wrapped != nullptr)
			{
				const size_t align = sizeof(void*);
				const size_t start = (sizeof(pl_tex_t) + align - 1u) & ~(align - 1u);
				const size_t stop = start + 16u * align;
				const char* base = reinterpret_cast<const char*>(wrapped);
				for (size_t off = start; off <= stop; off += align)
				{
					const void* cand = nullptr;
					std::memcpy(&cand, base + off, sizeof(void*));
					if (cand != nullptr && (cand == static_cast<const void*>(probeRes) || cand == static_cast<const void*>(probeTex)))
					{
						plTexResOffset = off;
						offsetValid = true;
						break;
					}
				}
				pl_tex_destroy(gpu, &wrapped);
			}
			if (probeRes)
				probeRes->Release();
			probeTex->Release();
			return offsetValid;
		}

		ID3D11ShaderResourceView* SrvFromRawView(ID3D11Device* dev, void* rawView, int expectedComponents)
		{
			if (!dev || !rawView)
				return nullptr;
			ID3D11ShaderResourceView* srv = static_cast<ID3D11ShaderResourceView*>(rawView);
			ID3D11Device* vDev = nullptr;
			srv->GetDevice(&vDev);
			if (vDev) vDev->Release();
			if (vDev != dev)
				return nullptr;
			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			srv->GetDesc(&sd);
			if (sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
				return nullptr;
			if (expectedComponents == 1 && (sd.Format == DXGI_FORMAT_R16G16_UNORM || sd.Format == DXGI_FORMAT_R32G32_FLOAT))
				return nullptr;
			return srv;
		}

		ID3D11ShaderResourceView* SrvForPlTex(ID3D11Device* dev, pl_gpu gpu, pl_tex tex, int wantComponents, float* outNeutral = nullptr)
		{
			if (!dev || !gpu || !tex || !tex->params.sampleable || !tex->params.format ||
				tex->params.w <= 0 || tex->params.h <= 0 || tex->params.format->num_components != wantComponents)
				return nullptr;
			if (!EnsureProbed(dev, gpu))
				return nullptr;
			ID3D11Resource* rawRes = nullptr;
			std::memcpy(&rawRes, reinterpret_cast<const char*>(tex) + plTexResOffset, sizeof(void*));
			if (!rawRes)
				return nullptr;
			D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
			rawRes->GetType(&dim);
			if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
				return nullptr;
			ID3D11Texture2D* tex2d = nullptr;
			if (FAILED(rawRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex2d))) || !tex2d)
				return nullptr;

			if (outNeutral != nullptr)
			{
				D3D11_TEXTURE2D_DESC td{};
				tex2d->GetDesc(&td);
				if (td.Format == DXGI_FORMAT_NV12 || tex->params.format->component_depth[0] == 8)
					*outNeutral = 128.0f / 255.0f;
				else if (tex->params.format->type == PL_FMT_UNORM)
					*outNeutral = 32768.0f / 65535.0f;
				else
					*outNeutral = 0.0f;
			}

			for (size_t i = 0; i < kSrvCacheCap; ++i)
			{
				if (srvCache[i].tex == tex2d && srvCache[i].components == wantComponents && srvCache[i].srv != nullptr)
				{
					tex2d->Release();
					return srvCache[i].srv;
				}
			}

			ID3D11ShaderResourceView* created = nullptr;
			if (!FastObjectGpu::CreateZeroCopySrvForResource(dev, tex2d, wantComponents, created) || !created)
			{
				tex2d->Release();
				return nullptr;
			}
			tex2d->Release();

			SrvCacheEntry& slot = srvCache[nextCacheSlot % kSrvCacheCap];
			nextCacheSlot = (nextCacheSlot + 1u) % kSrvCacheCap;
			if (slot.srv != nullptr)
				slot.srv->Release();
			slot.tex = tex2d;
			slot.components = wantComponents;
			slot.srv = created;
			return created;
		}
	};

	FastObjectHostConnection::FastObjectHostConnection() = default;

	FastObjectHostConnection::~FastObjectHostConnection()
	{
		// If destroyed after pl_d3d11_destroy without an earlier OnGpuReleased/Release call,
		// abandon any retained libplacebo wrapper pointers instead of dereferencing a dead pl_gpu.
		if (p13ChromaBridge_)
		{
			p13ChromaBridge_->AbandonDevice();
			p13ChromaBridge_.reset();
		}
		if (p10gReader_)
		{
			p10gReader_->AbandonDevice();
			p10gReader_.reset();
		}
		Release(nullptr);
	}

	void FastObjectHostConnection::AbandonGpuResources()
	{
		// B14: stop/join asyncWorker_ FIRST so no worker thread races while pointers are abandoned.
		std::shared_ptr<FastObjectAsyncWorker> workerToStop;
		{
			std::lock_guard<std::mutex> lock(snapshotMutex_);
			active_.store(false, std::memory_order_release);
			workerToStop.swap(asyncWorker_);
			publishedTrackSet_ = FastObjectTrackSet{};
			hasPublishedTrackSet_ = false;
			resolvedHistory_.clear();
		}
		if (workerToStop)
			workerToStop->Stop();
		if (p13ChromaBridge_)
		{
			p13ChromaBridge_->AbandonDevice();
			p13ChromaBridge_.reset();
		}
		if (p10gReader_)
		{
			p10gReader_->AbandonDevice();
			p10gReader_.reset();
		}
		if (zeroCopyBridge_)
		{
			zeroCopyBridge_->Clear();
			zeroCopyBridge_.reset();
		}
		for (CachedFrame& c : frameCache_)
		{
			c.ResetExtChroma();
			c.p1GpuPin = VpSkeleton::AcquireResult{};
			c.p1LumaSrv = nullptr;
		}
		for (InFlightSubmission& sub : inFlight_)
		{
			sub.chromaKeepAlive[0].reset();
			sub.chromaKeepAlive[1].reset();
			sub.chromaKeepAlive[2].reset();
			for (VpSkeleton::AcquireResult& pin : sub.zeroCopyChromaPins)
				pin = VpSkeleton::AcquireResult{};
		}
		hasSweptMaskForFrame_ = false;
		lastSweptMaskFrameIndex_ = 0u;
		gpu_.AbandonDevice();
		uploader_.AbandonDevice();
		device_ = nullptr;
		UpdateVramDeclaration();
		WithdrawDemand();
		ClearRuntimeBuffers();
		ResetPublishedSnapshot();
	}

	bool FastObjectHostConnection::LatestTrackSet(FastObjectTrackSet& out) const
	{
		std::lock_guard<std::mutex> lock(snapshotMutex_);
		if (!hasPublishedTrackSet_)
			return false;
		out = publishedTrackSet_;
		return true;
	}

	std::shared_ptr<FastObjectAsyncWorker> FastObjectHostConnection::AcquireWorker() const
	{
		std::lock_guard<std::mutex> lock(snapshotMutex_);
		return asyncWorker_;
	}

	bool FastObjectHostConnection::TrackSetForFrame(uint64_t frameIndex, FastObjectTrackSet& out) const
	{
		if (!active_.load(std::memory_order_acquire) || frameIndex == 0u)
			return false;
		std::shared_ptr<FastObjectAsyncWorker> worker;
		{
			std::lock_guard<std::mutex> lock(snapshotMutex_);
			for (int i = static_cast<int>(resolvedHistory_.size()) - 1; i >= 0; --i)
			{
				if (resolvedHistory_[static_cast<size_t>(i)].hasFrame &&
					resolvedHistory_[static_cast<size_t>(i)].frameIndex == frameIndex)
				{
					out = resolvedHistory_[static_cast<size_t>(i)];
					return true;
				}
			}
			if (hasPublishedTrackSet_ && publishedTrackSet_.hasFrame && publishedTrackSet_.frameIndex == frameIndex)
			{
				out = publishedTrackSet_;
				return true;
			}
			worker = asyncWorker_;
		}
		if (worker && worker->TryGetResolvedTrackSet(frameIndex, out) && out.hasFrame && out.frameIndex == frameIndex)
			return true;
		return false;
	}

	bool FastObjectHostConnection::BuildTdSweptMaskForFrame(
		ID3D11DeviceContext* context,
		uint64_t frameIndex,
		int activeWidth,
		int activeHeight,
		float cropOriginX,
		float cropOriginY,
		ID3D11ShaderResourceView*& outSrv,
		ID3D11Texture2D** outTex)
	{
		outSrv = nullptr;
		if (outTex) *outTex = nullptr;
		if (!active_.load(std::memory_order_acquire) || frameIndex == 0u || context == nullptr ||
			device_ == nullptr || !gpu_.Available() || activeWidth <= 0 || activeHeight <= 0)
		{
			return false;
		}
		if (hasSweptMaskForFrame_ &&
			lastSweptMaskFrameIndex_ == frameIndex &&
			lastSweptMaskW_ == activeWidth &&
			lastSweptMaskH_ == activeHeight &&
			std::fabs(lastSweptMaskCropX_ - cropOriginX) < 1e-3f &&
			std::fabs(lastSweptMaskCropY_ - cropOriginY) < 1e-3f)
		{
			outSrv = gpu_.SweptCorridorMaskSrv();
			if (outTex) *outTex = gpu_.SweptCorridorMaskTexture();
			return true;
		}

		FastObjectTrackSet ts;
		if (!TrackSetForFrame(frameIndex, ts) || !ts.hasFrame || ts.count == 0u)
		{
			hasSweptMaskForFrame_ = false;
			return true;
		}

		GpuSweptMaskInput smIn;
		smIn.tracks = &ts;
		smIn.activeWidth = activeWidth;
		smIn.activeHeight = activeHeight;
		smIn.cellPx = 16;
		smIn.cropOriginX = cropOriginX;
		smIn.cropOriginY = cropOriginY;
		smIn.baseDilationPx = 2.0f;

		const size_t beforeBytes = gpu_.AllocatedVramBytes();
		uint32_t activeProtected = 0u;
		const bool ok = gpu_.BuildSweptCorridorMask(context, smIn, outSrv, outTex, &activeProtected);
		if (gpu_.AllocatedVramBytes() != beforeBytes)
			UpdateVramDeclaration();
		if (!ok)
		{
			hasSweptMaskForFrame_ = false;
			return false;
		}
		hasSweptMaskForFrame_ = (activeProtected > 0u && outSrv != nullptr);
		lastSweptMaskFrameIndex_ = frameIndex;
		lastSweptMaskW_ = activeWidth;
		lastSweptMaskH_ = activeHeight;
		lastSweptMaskCropX_ = cropOriginX;
		lastSweptMaskCropY_ = cropOriginY;
		return true;
	}

	ID3D11ShaderResourceView* FastObjectHostConnection::TdSweptMaskSrvForFrame(uint64_t frameIndex) const
	{
		if (!active_.load(std::memory_order_acquire) || !hasSweptMaskForFrame_ || frameIndex == 0u ||
			lastSweptMaskFrameIndex_ != frameIndex)
		{
			return nullptr;
		}
		return gpu_.SweptCorridorMaskSrv();
	}

	ID3D11Texture2D* FastObjectHostConnection::TdSweptMaskTextureForFrame(uint64_t frameIndex) const
	{
		if (!active_.load(std::memory_order_acquire) || !hasSweptMaskForFrame_ || frameIndex == 0u ||
			lastSweptMaskFrameIndex_ != frameIndex)
		{
			return nullptr;
		}
		return gpu_.SweptCorridorMaskTexture();
	}

	std::string FastObjectHostConnection::StatusShown() const
	{
		std::lock_guard<std::mutex> lock(statusMutex_);
		return statusShown_;
	}

	void FastObjectHostConnection::ResetPublishedSnapshot()
	{
		localTrackSet_ = FastObjectTrackSet{};
		std::lock_guard<std::mutex> lock(snapshotMutex_);
		publishedTrackSet_ = FastObjectTrackSet{};
		hasPublishedTrackSet_ = false;
		resolvedHistory_.clear();
	}

	void FastObjectHostConnection::InvalidatePendingInFlightBefore(uint64_t seq)
	{
		for (InFlightSubmission& s : inFlight_)
		{
			if (s.valid && s.frameIndex < seq)
				s.valid = false;
		}
	}

	namespace
	{
		bool IsSkeletonDemandOwner(const Vpv::Skeleton::IExternalDemand* demand) noexcept
		{
			if (demand == nullptr)
				return false;
			if (demand == Vpv::Skeleton::Demand())
				return true;
			const Vpv::Hub::ISkeletonModule* mod = dynamic_cast<const Vpv::Hub::ISkeletonModule*>(demand);
			return mod != nullptr && mod->Name() != nullptr && std::strcmp(mod->Name(), "skeleton") == 0;
		}
	}

	void FastObjectHostConnection::WithdrawDemand()
	{
		if (declaredHost_ == nullptr)
			return;
		Vpv::Skeleton::IExternalDemand* const demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand();
		if (demand != nullptr)
			demand->ClearExternalDemand(declaredHost_, this);
		if (!IsSkeletonDemandOwner(demand) && declaredChromaDemand_)
		{
			if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(declaredHost_))
				feed->SetChromaAheadWanted(false);
		}
		declaredHost_ = nullptr;
		declaredDemand_ = nullptr;
		demandInjected_ = false;
		declaredErasures_ = 0;
		declaredAheadNeed_ = 0;
		declaredChromaDemand_ = false;
	}

	void FastObjectHostConnection::UpdateVramDeclaration()
	{
		const size_t p10gBytes = p10gReader_ ? p10gReader_->AllocatedBytes() : 0u;
		const size_t totalBytes = gpu_.AllocatedVramBytes() + uploader_.AllocatedVramBytes() + p10gBytes;
		if (totalBytes == 0u)
		{
			if (vramDeclared_)
			{
				VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserFastObjects);
				vramDeclared_ = false;
				declaredVramBytes_ = 0;
			}
			return;
		}
		if (!vramDeclared_ || declaredVramBytes_ != totalBytes)
		{
			VpSkeleton::VramUsers::Instance().DeclareFixed(this, VpSkeleton::kUserFastObjects, static_cast<uint64_t>(totalBytes));
			VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserFastObjects, true);
			vramDeclared_ = true;
			declaredVramBytes_ = totalBytes;
		}
	}

	void FastObjectHostConnection::ClearRuntimeBuffers()
	{
		frameCache_.clear();
		frameCache_.shrink_to_fit();
		frameCacheNext_ = 0;
		inFlight_.clear();
		inFlight_.shrink_to_fit();
		inFlightNext_ = 0;
		if (p10gReader_)
			p10gReader_->ClearCache();
		extractWs_.reset();
		readbackBuf_.reset();
		dispatchPlan_.reset();
		newestSubmittedFrame_ = 0;
		lastSubmittedSeq_ = 0;
		hasLastSubmittedSeq_ = false;
		lastSubmittedTimestampSec_ = 0.0;
		lastDtFromPrevSec_ = 0.0;
		lastRenderedSeq_ = 0;
		hasLastRenderedSeq_ = false;
		prevPushedToWorker_ = 0;
		hasPrevPushedToWorker_ = false;
		lastObservedSeq_ = 0;
		prevObservedSeq_ = 0;
		prev2ObservedSeq_ = 0;
		lastResyncGen_ = 0;
		hasResyncGen_ = false;
		lastSrcW_ = 0;
		lastSrcH_ = 0;
		lastSourceBits_ = 10;
		lastSubmitForcedLumaOnly_ = false;
		gpuSubmissions_ = 0;
		dormantP7ScoutSkips_ = 0;
		staleGpuReadbacksDiscarded_ = 0;
		baselineStagingDrops_ = 0;
		chromaHostLumaOnlyForced_ = 0;
		chromaUploadScratch_.clear();
		chromaUploadScratch_.shrink_to_fit();
		chromaReadbackCbScratch_.clear();
		chromaReadbackCbScratch_.shrink_to_fit();
		chromaReadbackCrScratch_.clear();
		chromaReadbackCrScratch_.shrink_to_fit();
		++submissionEpoch_;
		gpuFailureReason_.clear();
		lastPublishedSkeletonMissing_ = false;
		gpuInitOrContextFailed_ = false;
		hasSweptMaskForFrame_ = false;
		lastSweptMaskFrameIndex_ = 0u;
		localTrackSet_ = FastObjectTrackSet{};
	}

	void FastObjectHostConnection::ResetPipelineState(bool resetSession, ID3D11DeviceContext* contextForOldDevice)
	{
		++submissionEpoch_;
		gpu_.ResetMadState();
		if (gpu_.Available() && contextForOldDevice != nullptr && gpu_.PendingCount() > 0)
		{
			gpu_.Flush(contextForOldDevice);
			if (!readbackBuf_)
				readbackBuf_ = std::make_unique<GpuReadbackResult>();
			while (gpu_.Collect(contextForOldDevice, /*wait=*/false, *readbackBuf_))
				++staleGpuReadbacksDiscarded_;
		}
		if (std::shared_ptr<FastObjectAsyncWorker> worker = AcquireWorker())
		{
			if (resetSession)
				worker->ResetSession();
			else
				worker->ResetScene();
		}
		uploader_.ResetLumaRing();
		frameCache_.clear();
		frameCacheNext_ = 0;
		inFlight_.clear();
		inFlightNext_ = 0;
		if (p10gReader_)
			p10gReader_->ClearCache();
		if (p13ChromaBridge_)
			p13ChromaBridge_->ClearWrappedTargets();
		baselineStagingDrops_ = gpu_.StagingDrops();
		lastDtFromPrevSec_ = 0.0;
		lastSubmitForcedLumaOnly_ = false;
		hasSweptMaskForFrame_ = false;
		lastSweptMaskFrameIndex_ = 0u;
		newestSubmittedFrame_ = 0;
		lastSubmittedSeq_ = 0;
		hasLastSubmittedSeq_ = false;
		lastSubmittedTimestampSec_ = 0.0;
		lastRenderedSeq_ = 0;
		hasLastRenderedSeq_ = false;
		prevPushedToWorker_ = 0;
		hasPrevPushedToWorker_ = false;
		lastObservedSeq_ = 0;
		prevObservedSeq_ = 0;
		prev2ObservedSeq_ = 0;
		lastPublishedSkeletonMissing_ = false;
		if (resetSession || gpuInitOrContextFailed_)
			gpuFailureReason_.clear();
		gpuInitOrContextFailed_ = false;
		ResetPublishedSnapshot();
	}

	void FastObjectHostConnection::ReleaseAllFallbacks(const FallbackSync& syncFallback)
	{
		if (!fallbacksSynced_)
			return;
		fallbacksSynced_ = false;
		if (!syncFallback)
			return;
		const Config offCfg;
		const FastObjectTrackSet emptySet;
		for (const FallbackCatalog::Decision& d : FallbackDecisions(offCfg, emptySet))
			syncFallback(d);
		syncFallback(FallbackGpu(false, false));
		syncFallback(FallbackAsync(false, false));
	}

	void FastObjectHostConnection::Release(const FallbackSync& syncFallback)
	{
		std::shared_ptr<FastObjectAsyncWorker> workerToStop;
		{
			std::lock_guard<std::mutex> lock(snapshotMutex_);
			if (!active_.load(std::memory_order_acquire) &&
				declaredHost_ == nullptr &&
				!vramDeclared_ &&
				device_ == nullptr &&
				!p10gReader_ &&
				!p13ChromaBridge_ &&
				!asyncWorker_ &&
				!fallbacksSynced_)
			{
				return;
			}
			active_.store(false, std::memory_order_release);
			workerToStop.swap(asyncWorker_);
			publishedTrackSet_ = FastObjectTrackSet{};
			hasPublishedTrackSet_ = false;
			resolvedHistory_.clear();
		}
		if (workerToStop)
			workerToStop->Stop();
		if (p13ChromaBridge_)
		{
			p13ChromaBridge_->Release();
			p13ChromaBridge_.reset();
		}
		if (p10gReader_)
		{
			p10gReader_->Release();
			p10gReader_.reset();
		}
		if (zeroCopyBridge_)
		{
			zeroCopyBridge_->Clear();
			zeroCopyBridge_.reset();
		}
		gpu_.Release();
		uploader_.Release();
		device_ = nullptr;
		UpdateVramDeclaration();
		WithdrawDemand();
		ClearRuntimeBuffers();
		ReleaseAllFallbacks(syncFallback);
		ResetPublishedSnapshot();

		{
			std::lock_guard<std::mutex> lock(statusMutex_);
			status_.clear();
			statusShown_.clear();
		}
	}

	void FastObjectHostConnection::DrainReadyForFrame(
		const VpvRenderer::Fields* settings,
		ID3D11Device* device,
		uint64_t targetSeq,
		double dtSec)
	{
		if (!active_.load(std::memory_order_acquire) ||
			settings == nullptr ||
			settings->pipelineOriginalPathway ||
			!settings->fastObjects ||
			device == nullptr)
		{
			return;
		}
		if (device != device_ || !gpu_.Available())
			return;

		Config cfg = ConfigFromSettings(*settings);
		cfg.lumaBitDepth = (lastSourceBits_ >= 8 && lastSourceBits_ <= 16) ? lastSourceBits_ : 10;
		if (!cfg.enabled || cfg.originalPathway)
			return;

		if (p10gReader_)
			p10gReader_->DrainReady();

		ID3D11DeviceContext* ctx = nullptr;
		device->GetImmediateContext(&ctx);
		if (ctx != nullptr)
		{
			DrainGpuReadbacks(cfg, ctx);
			ctx->Release();
		}

		uint32_t waitUs = 0u;
		if (targetSeq != 0u)
		{
			const double effDt = (dtSec > 0.0 && std::isfinite(dtSec)) ? dtSec : lastDtFromPrevSec_;
			if (effDt > 0.0 && std::isfinite(effDt))
			{
				const double quarterFrameUs = 0.25 * effDt * 1.0e6;
				const double maxWaitUs = DelayBudget::kProcessingAllowanceMs * 1000.0;
				waitUs = static_cast<uint32_t>((std::min)(quarterFrameUs, maxWaitUs));
			}
			else
			{
				waitUs = 2000u;
			}
		}
		HarvestCompletedWorkerResult(targetSeq, waitUs);
	}

	void FastObjectHostConnection::OnSettingsApplied(
		const VpvRenderer::Fields* settings,
		bool originalPathway,
		const FallbackSync& syncFallback)
	{
		if (!active_.load(std::memory_order_acquire) && declaredHost_ == nullptr && !vramDeclared_)
			return;
		if (settings == nullptr || originalPathway || !settings->fastObjects)
			Release(syncFallback);
	}

	void FastObjectHostConnection::EnsureDemand(const Frame& f, const Config& cfg, Vpv::Skeleton::IExternalDemand* demand)
	{
		if (demand == nullptr || f.host == nullptr)
			return;
		const uint64_t erasures = demand->ExternalErasures(f.host);
		if (declaredHost_ == f.host && declaredDemand_ == demand &&
			declaredErasures_ == erasures && declaredChromaDemand_ == cfg.enableChromaResidual)
		{
			return;
		}
		if (declaredHost_ != nullptr)
			WithdrawDemand();

		VpSkeleton::ConsumerDecl d;
		d.id = kConsumerId;
		d.name = "fast objects (sports ball tracker)";
		d.aheadDepth = static_cast<uint8_t>((std::min<uint16_t>)(kFastObjAheadNeed, VpSkeleton::kAheadCeiling));
		VpSkeleton::AddConsume(d, VpSkeleton::kP1HalfLuma, 2);
		VpSkeleton::AddConsume(d, VpSkeleton::kP4SourceStats, 1);
		VpSkeleton::AddConsume(d, VpSkeleton::kP7CameraFit, 1);
		VpSkeleton::AddConsume(d, VpSkeleton::kP8CameraLabels, 0);
		VpSkeleton::AddConsume(d, VpSkeleton::kP9CameraSmoothed, 1);
		VpSkeleton::AddConsume(d, VpSkeleton::kP10gGrainLevel, 0);
		if (cfg.enableChromaResidual)
			VpSkeleton::AddConsume(d, VpSkeleton::kP13SourceRing, 2);

		std::vector<VpSkeleton::ConsumerDecl> consumers;
		consumers.push_back(d);

		const uint64_t before = demand->ExternalErasures(f.host);
		demand->SetRaisingExternalDemandWithAhead(
			f.host, this, consumers, std::vector<VpSkeleton::ProductId>(),
			std::string("fast objects"), kFastObjAheadNeed, "fast objects");
		if (!IsSkeletonDemandOwner(demand))
		{
			if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(f.host))
				feed->SetChromaAheadWanted(cfg.enableChromaResidual);
		}
		declaredHost_ = f.host;
		declaredDemand_ = demand;
		demandInjected_ = (f.demand != nullptr);
		declaredErasures_ = before;
		declaredAheadNeed_ = kFastObjAheadNeed;
		declaredChromaDemand_ = cfg.enableChromaResidual;
	}

	bool FastObjectHostConnection::EnsureGpu(ID3D11Device* device)
	{
		if (device == nullptr)
		{
			gpuFailureReason_ = "no D3D11 device available";
			gpuInitOrContextFailed_ = true;
			return false;
		}
		if (device_ == device && gpu_.Available())
		{
			if (gpuInitOrContextFailed_)
			{
				gpuFailureReason_.clear();
				gpuInitOrContextFailed_ = false;
			}
			return true;
		}
		// SCO-S-3 device-recreate safe: abandon dead-device pl_gpu wrappers and release D3D11 resources before binding to a new device.
		if (device_ != nullptr && device_ != device)
		{
			if (p13ChromaBridge_)
			{
				p13ChromaBridge_->AbandonDevice();
				p13ChromaBridge_.reset();
			}
			if (p10gReader_)
			{
				p10gReader_->AbandonDevice();
				p10gReader_.reset();
			}
			if (zeroCopyBridge_)
			{
				zeroCopyBridge_->Clear();
				zeroCopyBridge_.reset();
			}
			gpu_.Release();
			uploader_.Release();
			ResetPipelineState(/*resetSession=*/true, nullptr);
			device_ = nullptr;
			UpdateVramDeclaration();
		}

		std::string why;
		if (!gpu_.Init(device, &why))
		{
			gpuFailureReason_ = why.empty() ? std::string(GpuFailureText(gpu_.LastFailure())) : why;
			gpuInitOrContextFailed_ = true;
			gpu_.Release();
			uploader_.Release();
			UpdateVramDeclaration();
			return false;
		}
		if (!uploader_.Init(device, &why))
		{
			gpuFailureReason_ = why.empty() ? "FastObjectGpuUploader init failed" : why;
			gpuInitOrContextFailed_ = true;
			gpu_.Release();
			uploader_.Release();
			UpdateVramDeclaration();
			return false;
		}
		device_ = device;
		gpuFailureReason_.clear();
		gpuInitOrContextFailed_ = false;
		UpdateVramDeclaration();
		return true;
	}

	FastObjectHostConnection::CachedFrame* FastObjectHostConnection::FindCachedFrame(uint64_t seq)
	{
		if (seq == 0u)
			return nullptr;
		for (CachedFrame& c : frameCache_)
		{
			if (c.valid && c.seq == seq)
				return &c;
		}
		return nullptr;
	}

	FastObjectHostConnection::CachedFrame* FastObjectHostConnection::StoreP1Frame(
		VpSkeleton::SkeletonMemo* memo, uint64_t seq, int srcW, int srcH, void* plGpu)
	{
		if (memo == nullptr || seq == 0u)
			return nullptr;
		pl_gpu gpuHandle = static_cast<pl_gpu>(plGpu);
		auto tryResolveZeroCopyP1 = [&](CachedFrame& slot)
		{
			if (slot.p1LumaSrv != nullptr || device_ == nullptr)
				return;
			if (!zeroCopyBridge_)
				zeroCopyBridge_ = std::make_unique<ZeroCopySrvBridge>();
			if (zeroCopyBridge_->p1GpuDefaultUnsupported)
				return;
			const VpSkeleton::AcquireResult rg = memo->Acquire(
				VpSkeleton::kP1HalfLuma, seq, VpSkeleton::AcquireForm::Gpu);
			if (!rg.Ok() || !rg.gpu.Valid())
			{
				const std::string why = memo->LastCause(VpSkeleton::kP1HalfLuma);
				if (why.find("matcher pyramid") != std::string::npos)
					zeroCopyBridge_->p1GpuDefaultUnsupported = true;
				return;
			}
			ID3D11ShaderResourceView* srv = zeroCopyBridge_->SrvFromRawView(device_, rg.gpu.view, 1);
			if (!srv && gpuHandle != nullptr && rg.gpu.resource != nullptr)
				srv = zeroCopyBridge_->SrvForPlTex(device_, gpuHandle, static_cast<pl_tex>(rg.gpu.resource), 1);
			if (srv != nullptr)
			{
				if (slot.p1W <= 0 && rg.gpu.width > 0u) slot.p1W = static_cast<int>(rg.gpu.width);
				if (slot.p1H <= 0 && rg.gpu.height > 0u) slot.p1H = static_cast<int>(rg.gpu.height);
				if (slot.srcW <= 0 && slot.p1W > 0) slot.srcW = slot.p1W * 2;
				if (slot.srcH <= 0 && slot.p1H > 0) slot.srcH = slot.p1H * 2;
				slot.p1GpuPin = rg;
				slot.p1LumaSrv = srv;
			}
		};

		if (CachedFrame* existing = FindCachedFrame(seq))
		{
			if (existing->p1LumaSrv == nullptr && device_ != nullptr)
				tryResolveZeroCopyP1(*existing);
			return existing;
		}

		CachedFrame probeSlot{};
		probeSlot.seq = seq;
		probeSlot.srcW = srcW;
		probeSlot.srcH = srcH;
		tryResolveZeroCopyP1(probeSlot);

		const VpSkeleton::AcquireResult r = memo->Acquire(
			VpSkeleton::kP1HalfLuma, seq, VpSkeleton::AcquireForm::Cpu);
		const bool haveCpu = (r.Ok() && r.cpu != nullptr && r.cpuBytes > 0u);
		if (!haveCpu && probeSlot.p1LumaSrv == nullptr)
			return nullptr;

		int effSrcW = srcW > 0 ? srcW : probeSlot.srcW;
		int effSrcH = srcH > 0 ? srcH : probeSlot.srcH;
		int pw = probeSlot.p1W;
		int ph = probeSlot.p1H;
		if (haveCpu && r.gpu.width > 0u && r.gpu.height > 0u)
		{
			pw = static_cast<int>(r.gpu.width);
			ph = static_cast<int>(r.gpu.height);
			if (effSrcW <= 0) effSrcW = pw * 2;
			if (effSrcH <= 0) effSrcH = ph * 2;
		}
		else if ((pw <= 0 || ph <= 0) && effSrcW > 0 && effSrcH > 0)
		{
			pw = static_cast<int>(VpUnit::HalfLuma::HalfDim(static_cast<uint32_t>(effSrcW)));
			ph = static_cast<int>(VpUnit::HalfLuma::HalfDim(static_cast<uint32_t>(effSrcH)));
		}
		if (pw <= 0 || ph <= 0)
			return nullptr;

		const size_t nPix = static_cast<size_t>(pw) * static_cast<size_t>(ph);
		if (haveCpu && r.cpuBytes < nPix * sizeof(uint16_t) && probeSlot.p1LumaSrv == nullptr)
			return nullptr;

		if (frameCache_.size() < kFrameCacheSlots)
			frameCache_.resize(kFrameCacheSlots);
		CachedFrame& slot = frameCache_[frameCacheNext_ % kFrameCacheSlots];
		frameCacheNext_ = (frameCacheNext_ + 1u) % kFrameCacheSlots;

		slot = CachedFrame{};
		slot.seq = seq;
		slot.p1W = pw;
		slot.p1H = ph;
		slot.srcW = effSrcW;
		slot.srcH = effSrcH;
		slot.p1GpuPin = std::move(probeSlot.p1GpuPin);
		slot.p1LumaSrv = probeSlot.p1LumaSrv;
		if (haveCpu && r.cpuBytes >= nPix * sizeof(uint16_t))
		{
			const uint16_t* srcU16 = reinterpret_cast<const uint16_t*>(r.cpu);
			slot.p1LumaU16 = std::make_shared<std::vector<uint16_t>>(srcU16, srcU16 + nPix);
		}
		slot.valid = true;
		return &slot;
	}

	FastObjectHostConnection::InFlightSubmission* FastObjectHostConnection::AllocInFlightSlot(uint64_t frameIndex, uint64_t submissionToken)
	{
		if (inFlight_.size() < kInFlightSlots)
			inFlight_.resize(kInFlightSlots);
		for (InFlightSubmission& s : inFlight_)
		{
			if (s.valid && s.frameIndex == frameIndex && s.submissionToken == submissionToken)
				return &s;
		}
		InFlightSubmission& slot = inFlight_[inFlightNext_ % kInFlightSlots];
		inFlightNext_ = (inFlightNext_ + 1u) % kInFlightSlots;
		slot.valid = false;
		return &slot;
	}

	FastObjectHostConnection::InFlightSubmission* FastObjectHostConnection::FindInFlightSlot(uint64_t frameIndex, uint64_t submissionToken)
	{
		for (InFlightSubmission& s : inFlight_)
		{
			if (s.valid && s.frameIndex == frameIndex &&
				s.submissionToken == submissionToken &&
				s.submissionEpoch == submissionEpoch_)
				return &s;
		}
		return nullptr;
	}

	void FastObjectHostConnection::DrainGpuReadbacks(const Config& cfg, ID3D11DeviceContext* context)
	{
		if (!gpu_.Available() || context == nullptr || gpu_.PendingCount() <= 0)
			return;
		if (!readbackBuf_)
			readbackBuf_ = std::make_unique<GpuReadbackResult>();
		if (!extractWs_)
			extractWs_ = std::make_unique<ResidualWorkspace>();

		while (gpu_.Collect(context, /*wait=*/false, *readbackBuf_))
		{
			const GpuReadbackResult& rb = *readbackBuf_;
			InFlightSubmission* sub = FindInFlightSlot(rb.frameIndex, rb.submissionToken);
			if (sub == nullptr)
			{
				++staleGpuReadbacksDiscarded_;
				continue;
			}
			// Monotonic guard: never deliver an older GPU readback after a newer frame (e.g. post-abstain/cut) entered Stage B.
			if (hasPrevPushedToWorker_ && sub->frameIndex <= prevPushedToWorker_)
			{
				sub->valid = false;
				continue;
			}

			ResidualInput cpuIn;
			if (sub->lumaPrevU16 && sub->lumaCurU16 && sub->lumaNextU16)
			{
				cpuIn.lumaPrevU16 = sub->lumaPrevU16->data();
				cpuIn.lumaCurU16 = sub->lumaCurU16->data();
				cpuIn.lumaNextU16 = sub->lumaNextU16->data();
			}
			cpuIn.width = sub->p1W;
			cpuIn.height = sub->p1H;
			cpuIn.sourceScale = sub->sourceScale;
			cpuIn.camPrevToCur = sub->camPrevToCur;
			cpuIn.camCurToNext = sub->camCurToNext;
			cpuIn.camPrevUsable = sub->camPrevUsable;
			cpuIn.camNextUsable = sub->camNextUsable;
			cpuIn.camSigmaPx = sub->camSigmaPx;
			cpuIn.picture = sub->picture;
			cpuIn.sceneDiscontinuity = sub->sceneDiscontinuity;
			cpuIn.causalTwoBack = sub->causalTwoBack;
			cpuIn.dtFromPrevSec = sub->dtFromPrevSec;
			ApplyU7FadeToResidual(sub->prevFadeFit, sub->nextFadeFit, cpuIn);
			if (!sub->grainVar.empty() && sub->grainGridW > 0 && sub->grainGridH > 0)
			{
				cpuIn.grainVarMap = sub->grainVar.data();
				cpuIn.grainGridW = sub->grainGridW;
				cpuIn.grainGridH = sub->grainGridH;
				cpuIn.grainBlockSrcPx = sub->grainBlockSrcPx;
				if (p10gReader_)
					p10gReader_->GetInFlightOrigin(sub->submissionToken, cpuIn.grainOriginSrcX, cpuIn.grainOriginSrcY);
				cpuIn.uniformGrainSigma = -1.0;
			}
			if (sub->p7Blocks && sub->p7Blocks->gridW > 0 && sub->p7Blocks->gridH > 0)
			{
				const CameraModel::BlockData& b = *sub->p7Blocks;
				const size_t nBlk = static_cast<size_t>(b.gridW) * static_cast<size_t>(b.gridH);
				const double blkPx = (b.blockSize > 0.0) ? b.blockSize : 16.0;
				cpuIn.p7GridW = b.gridW;
				cpuIn.p7GridH = b.gridH;
				cpuIn.p7BlockSrcPx = blkPx;
				cpuIn.p7AbsThresholdPx = b.absThresholdPx;
				cpuIn.p7RelThreshold = b.relThreshold;
				if (b.resX.size() >= nBlk && b.resY.size() >= nBlk)
				{
					cpuIn.p7BlockResX = b.resX.data();
					cpuIn.p7BlockResY = b.resY.data();
				}
				if (b.modelX.size() >= nBlk && b.modelY.size() >= nBlk)
				{
					cpuIn.p7BlockModelX = b.modelX.data();
					cpuIn.p7BlockModelY = b.modelY.data();
				}
				if (b.label.size() >= nBlk)
				{
					cpuIn.p7BlockLabels = b.label.data();
					cpuIn.blockLabels = b.label.data();
				}
				if (b.excluded.size() >= nBlk)
				{
					cpuIn.p7BlockExcluded = b.excluded.data();
					cpuIn.blockExcluded = b.excluded.data();
				}
				cpuIn.guardGridW = b.gridW;
				cpuIn.guardGridH = b.gridH;
				cpuIn.guardBlockSrcPx = blkPx;
			}
			if (!sub->guardGrid.empty() && sub->guardGridW > 0 && sub->guardGridH > 0)
			{
				cpuIn.prebuiltGuardGrid = sub->guardGrid.data();
				cpuIn.guardGridW = sub->guardGridW;
				cpuIn.guardGridH = sub->guardGridH;
				cpuIn.guardBlockSrcPx = sub->guardBlockSrcPx;
			}
			if (!sub->allZeroCopyLuma && sub->hasChroma && rb.chromaUsed && rb.totalActiveCells > 0u)
			{
				int cw0 = sub->chromaW, ch0 = sub->chromaH;
				int cw1 = sub->chromaW, ch1 = sub->chromaH;
				int cw2 = sub->chromaW, ch2 = sub->chromaH;
				if (ResolveCpuChromaForSeq(context, sub->prevSeq, sub->cbPrev, sub->crPrev, cw0, ch0) &&
					ResolveCpuChromaForSeq(context, sub->frameIndex, sub->cbCur, sub->crCur, cw1, ch1) &&
					ResolveCpuChromaForSeq(context, sub->thirdSeq, sub->cbNext, sub->crNext, cw2, ch2) &&
					cw0 > 0 && ch0 > 0 && cw0 == cw1 && cw1 == cw2 && ch0 == ch1 && ch1 == ch2)
				{
					cpuIn.cbPrev = sub->cbPrev->data();
					cpuIn.cbCur = sub->cbCur->data();
					cpuIn.cbNext = sub->cbNext->data();
					cpuIn.crPrev = sub->crPrev->data();
					cpuIn.crCur = sub->crCur->data();
					cpuIn.crNext = sub->crNext->data();
					cpuIn.chromaWidth = cw1;
					cpuIn.chromaHeight = ch1;
				}
			}

			ResidualOutput stageA;
			const bool stageAOk = ExtractBlobsFromGpuCells(cfg, cpuIn, rb, *extractWs_, stageA);

			AsyncStageBJob job;
			job.cfg = cfg;
			job.frameIndex = sub->frameIndex;
			job.timestampSec = sub->timestampSec;
			job.dtFromPrevSec = sub->dtFromPrevSec;
			job.resyncGeneration = sub->resyncGeneration;
			job.pairVectorsValid = sub->pairVectorsValid;
			job.repeatOfPrevious = sub->repeatOfPrevious;
			job.camPrevToCur = sub->camPrevToCur;
			job.camCurToNext = sub->camCurToNext;
			job.camPrevUsable = sub->camPrevUsable;
			job.camNextUsable = sub->camNextUsable;
			job.camSigmaPx = sub->camSigmaPx;
			job.picture = sub->picture;
			job.width = sub->p1W;
			job.height = sub->p1H;
			job.sourceScale = sub->sourceScale;
			job.sceneDiscontinuity = sub->sceneDiscontinuity;
			job.causalTwoBack = sub->causalTwoBack;
			job.hasSharedNoise = sub->hasSharedNoise;
			job.justWokeFromP7Scout = sub->justWokeFromP7Scout;
			job.dormantQ4Heartbeat = sub->dormantQ4Heartbeat || rb.dormantCoarse;
			job.lumaPrevSeq = sub->prevSeq;
			job.lumaPrevU16 = sub->lumaPrevU16;
			job.lumaCurU16 = sub->lumaCurU16;
			job.p7Blocks = sub->p7Blocks;
			job.stageA = stageA;
			job.stageAOk = stageAOk;
			job.lagFrames = (newestSubmittedFrame_ > sub->frameIndex)
				? static_cast<uint32_t>((std::min<uint64_t>)(newestSubmittedFrame_ - sub->frameIndex, 0xFFFFFFFFull))
				: 0u;
			job.dispatchedTileCount = rb.dispatchedTileCount;
			job.activeTileCap = rb.activeTileCap;
			job.tilesDroppedCap = rb.tilesDroppedCap;
			job.tileOnlyActive = rb.tileOnlyActive;
			job.activeTilesCapped = rb.activeTilesCapped;

			// Audit H1 / L5: resolve the previous frame when bidirectional look-ahead is active so
			// it has its (t+1) observation in the ring (Valid possible); in causal mode resolve current (at most Predicted).
			if (sub->causalTwoBack || !stageAOk)
			{
				job.doResolve = true;
				job.resolveTargetFrameIndex = sub->frameIndex;
			}
			else if (hasPrevPushedToWorker_ && prevPushedToWorker_ < sub->frameIndex)
			{
				job.doResolve = true;
				job.resolveTargetFrameIndex = prevPushedToWorker_;
			}
			else
			{
				job.doResolve = true;
				job.resolveTargetFrameIndex = sub->frameIndex;
			}

			if (std::shared_ptr<FastObjectAsyncWorker> worker = AcquireWorker())
				(void)worker->SubmitStageBJob(job);
			prevPushedToWorker_ = sub->frameIndex;
			hasPrevPushedToWorker_ = true;
			sub->chromaKeepAlive[0].reset();
			sub->chromaKeepAlive[1].reset();
			sub->chromaKeepAlive[2].reset();
			for (VpSkeleton::AcquireResult& pin : sub->zeroCopyChromaPins)
				pin = VpSkeleton::AcquireResult{};
			sub->cbPrev.reset();
			sub->cbCur.reset();
			sub->cbNext.reset();
			sub->crPrev.reset();
			sub->crCur.reset();
			sub->crNext.reset();
			sub->lumaPrevU16.reset();
			sub->lumaCurU16.reset();
			sub->lumaNextU16.reset();
			sub->p7Blocks.reset();
			sub->valid = false;
		}
	}

	bool FastObjectHostConnection::ResolveCpuChromaForSeq(
		ID3D11DeviceContext* context,
		uint64_t seq,
		std::shared_ptr<const std::vector<float>>& ioCb,
		std::shared_ptr<const std::vector<float>>& ioCr,
		int& outCw,
		int& outCh)
	{
		if (ioCb && ioCr && !ioCb->empty() && ioCb->size() == ioCr->size() && outCw > 0 && outCh > 0)
			return true;
		CachedFrame* cf = FindCachedFrame(seq);
		if (cf != nullptr && cf->p1Cb && cf->p1Cr && !cf->p1Cb->empty() &&
			cf->p1Cb->size() == cf->p1Cr->size() && cf->chromaW > 0 && cf->chromaH > 0)
		{
			ioCb = cf->p1Cb;
			ioCr = cf->p1Cr;
			outCw = cf->chromaW;
			outCh = cf->chromaH;
			return true;
		}
		int stCw = 0, stCh = 0;
		if (!uploader_.TryReadStagedChroma(context, seq, chromaReadbackCbScratch_, chromaReadbackCrScratch_, stCw, stCh) ||
			stCw <= 0 || stCh <= 0)
		{
			return false;
		}
		auto cbBuf = std::make_shared<std::vector<float>>(chromaReadbackCbScratch_);
		auto crBuf = std::make_shared<std::vector<float>>(chromaReadbackCrScratch_);
		if (cf != nullptr)
		{
			cf->chromaW = stCw;
			cf->chromaH = stCh;
			cf->p1Cb = cbBuf;
			cf->p1Cr = crBuf;
		}
		ioCb = std::move(cbBuf);
		ioCr = std::move(crBuf);
		outCw = stCw;
		outCh = stCh;
		return true;
	}

	bool FastObjectHostConnection::EnsureFrameChroma(
		const Frame& f,
		Vpv::Skeleton::IExternalDemand* demand,
		VpSkeleton::SkeletonMemo* fallbackMemo,
		uint64_t seq,
		CachedFrame* p1Slot,
		bool needCpuStage,
		ID3D11ShaderResourceView*& outSrv,
		int& outCw,
		int& outCh,
		float& outNeutral,
		std::shared_ptr<void>& outKeepAlive)
	{
		outSrv = nullptr;
		outCw = 0;
		outCh = 0;
		outNeutral = 32768.0f / 65535.0f;
		outKeepAlive.reset();
		if (f.context == nullptr || seq == 0u || p1Slot == nullptr || p1Slot->p1W <= 0 || p1Slot->p1H <= 0)
			return false;

		const int targetW = p1Slot->p1W;
		const int targetH = p1Slot->p1H;

		if (p1Slot->extChromaSrv != nullptr && p1Slot->chromaW > 0 && p1Slot->chromaH > 0)
		{
			int stW = 0, stH = 0;
			float stNeutral = p1Slot->chromaNeutral;
			if (!needCpuStage ||
				(p1Slot->p1Cb && p1Slot->p1Cr) ||
				uploader_.InspectAndStagePackedChromaSrv(f.context, seq, p1Slot->extChromaSrv.get(), stW, stH, stNeutral))
			{
				outSrv = p1Slot->extChromaSrv.get();
				outCw = p1Slot->chromaW;
				outCh = p1Slot->chromaH;
				outNeutral = p1Slot->chromaNeutral;
				outKeepAlive = p1Slot->extChromaKeepAlive;
				return true;
			}
		}

		if (uploader_.LookupChromaRingSrv(seq, outSrv, outCw, outCh, outNeutral) &&
			outSrv != nullptr && outCw > 0 && outCh > 0)
		{
			if (!needCpuStage || (p1Slot->p1Cb && p1Slot->p1Cr && p1Slot->chromaW == outCw && p1Slot->chromaH == outCh))
				return true;
			int stW = 0, stH = 0;
			float stNeutral = outNeutral;
			if (uploader_.InspectAndStagePackedChromaSrv(f.context, seq, outSrv, stW, stH, stNeutral))
			{
				outNeutral = stNeutral;
				return true;
			}
		}

		if (f.host != nullptr)
		{
			std::shared_ptr<const Vpv::Capture::SourcePlaneSet> offered = Vpv::Capture::SourcePlanes::Find(f.host, seq);
			if (!offered)
			{
				offered = Vpv::Capture::SourcePlanes::FindSlotKept(
					f.host, seq, Vpv::Capture::SourcePlanes::CurrentGeneration(f.host));
			}
			if (offered && (offered->rgb || offered->planes < 2 || offered->tex[1] == nullptr ||
				offered->repr.sys == PL_COLOR_SYSTEM_DOLBYVISION))
			{
				return false;
			}
		}

		VpSkeleton::SkeletonMemo* memo = nullptr;
		if (demand != nullptr && f.host != nullptr)
		{
			const Vpv::Skeleton::FrameMemo fmSeq = demand->MemoFor(f.host, seq);
			if (fmSeq.Valid())
				memo = fmSeq.memo.get();
		}
		if (memo == nullptr)
			memo = fallbackMemo;
		if (memo == nullptr || memo->Released(seq))
			return false;

		VpSkeleton::VariantKey chromaVk{};
		chromaVk.plane = 2;

		if (memo->HasOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu) && memo->OnRenderThread())
		{
			const VpSkeleton::AcquireResult rGpu = memo->Acquire(
				VpSkeleton::kP13SourceRing, seq, VpSkeleton::AcquireForm::Gpu, chromaVk);
			if (rGpu.Ok())
			{
				const Vpv::Capture::SourcePlaneSet* facts = Vpv::Capture::SourcePlanes::FactsOf(rGpu);
				if (facts != nullptr && facts->repr.sys == PL_COLOR_SYSTEM_DOLBYVISION)
					return false;

				if (rGpu.gpu.view != nullptr)
				{
					ID3D11ShaderResourceView* candSrv = static_cast<ID3D11ShaderResourceView*>(rGpu.gpu.view);
					int cw = 0, ch = 0;
					float neutral = 0.5f;
					bool viewOk = false;
					if (needCpuStage)
					{
						viewOk = uploader_.InspectAndStagePackedChromaSrv(f.context, seq, candSrv, cw, ch, neutral);
					}
					else if (device_ != nullptr)
					{
						if (!zeroCopyBridge_)
							zeroCopyBridge_ = std::make_unique<ZeroCopySrvBridge>();
						if (zeroCopyBridge_->SrvFromRawView(device_, rGpu.gpu.view, 2) != nullptr)
						{
							D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
							candSrv->GetDesc(&sd);
							ID3D11Resource* res = nullptr;
							candSrv->GetResource(&res);
							if (res != nullptr)
							{
								ID3D11Texture2D* tex2d = nullptr;
								if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex2d))) && tex2d != nullptr)
								{
									D3D11_TEXTURE2D_DESC td{};
									tex2d->GetDesc(&td);
									cw = static_cast<int>(td.Width);
									ch = static_cast<int>(td.Height);
									if (sd.Format == DXGI_FORMAT_R8G8_UNORM) // PRECISION-OK OWNER-2026-12-04: analysis-only ball-detector NV12 chroma SRV inspection (never modifies video pixels)
									{
										neutral = 128.0f / 255.0f;
										viewOk = true;
									}
									else if (sd.Format == DXGI_FORMAT_R16G16_UNORM)
									{
										neutral = 32768.0f / 65535.0f;
										viewOk = true;
									}
									else if (sd.Format == DXGI_FORMAT_R16G16_FLOAT || sd.Format == DXGI_FORMAT_R32G32_FLOAT) // PRECISION-OK OWNER-2026-12-04: analysis-only ball-detector RG16F chroma SRV inspection (never modifies video pixels)
									{
										neutral = 0.0f;
										viewOk = true;
									}
									tex2d->Release();
								}
								res->Release();
							}
						}
					}
					if (viewOk && cw > 0 && ch > 0 &&
						((cw == targetW && ch == targetH) || (cw * 2 == targetW && ch * 2 == targetH)))
					{
						p1Slot->ResetExtChroma();
						candSrv->AddRef();
						p1Slot->extChromaSrv = std::shared_ptr<ID3D11ShaderResourceView>(
							candSrv, [](ID3D11ShaderResourceView* s) { if (s != nullptr) s->Release(); });
						p1Slot->extChromaKeepAlive = rGpu.gpu.keepAlive;
						p1Slot->chromaW = cw;
						p1Slot->chromaH = ch;
						p1Slot->chromaNeutral = neutral;
						outSrv = candSrv;
						outCw = cw;
						outCh = ch;
						outNeutral = neutral;
						outKeepAlive = rGpu.gpu.keepAlive;
						return true;
					}
				}
				if (rGpu.gpu.resource != nullptr && f.plGpu != nullptr)
				{
					pl_tex srcTexA = static_cast<pl_tex>(rGpu.gpu.resource);
					pl_tex srcTexB = nullptr;
					VpSkeleton::AcquireResult rPlane3;
					if (srcTexA != nullptr && srcTexA->params.format != nullptr &&
						srcTexA->params.format->num_components == 1)
					{
						if (facts != nullptr && facts->planes >= 3 && facts->tex[2] != nullptr)
						{
							srcTexB = facts->tex[2];
						}
						else
						{
							VpSkeleton::VariantKey crVk{};
							crVk.plane = 3;
							rPlane3 = memo->Acquire(VpSkeleton::kP13SourceRing, seq, VpSkeleton::AcquireForm::Gpu, crVk);
							if (rPlane3.Ok() && rPlane3.gpu.resource != nullptr)
								srcTexB = static_cast<pl_tex>(rPlane3.gpu.resource);
						}
					}

					const int sampleBits = (facts != nullptr && facts->repr.bits.sample_depth > 0)
						? facts->repr.bits.sample_depth
						: ((srcTexA != nullptr && srcTexA->params.format != nullptr && srcTexA->params.format->component_depth[0] > 0)
							? srcTexA->params.format->component_depth[0]
							: 16);
					const int colorBits = (facts != nullptr && facts->repr.bits.color_depth > 0)
						? facts->repr.bits.color_depth
						: sampleBits;
					const int bitShift = (facts != nullptr && facts->repr.bits.bit_shift >= 0)
						? facts->repr.bits.bit_shift
						: 0;
					const bool needsBitScale = (sampleBits > 8 && colorBits > 0 && colorBits + bitShift < sampleBits);
					const bool swapOrder = (srcTexB == nullptr && facts != nullptr &&
						facts->componentMapping[1][0] == 2 && facts->componentMapping[1][1] == 1);

					if (!needCpuStage && device_ != nullptr && srcTexA != nullptr && srcTexB == nullptr &&
						!needsBitScale && !swapOrder && srcTexA->params.format != nullptr &&
						srcTexA->params.format->num_components == 2 &&
						((srcTexA->params.w == targetW && srcTexA->params.h == targetH) ||
							(srcTexA->params.w * 2 == targetW && srcTexA->params.h * 2 == targetH)))
					{
						if (!zeroCopyBridge_)
							zeroCopyBridge_ = std::make_unique<ZeroCopySrvBridge>();
						float zcNeutral = (sampleBits <= 8) ? (128.0f / 255.0f) : (32768.0f / 65535.0f);
						ID3D11ShaderResourceView* zcSrv = zeroCopyBridge_->SrvForPlTex(
							device_, static_cast<pl_gpu>(f.plGpu), srcTexA, 2, &zcNeutral);
						if (zcSrv != nullptr)
						{
							p1Slot->ResetExtChroma();
							zcSrv->AddRef();
							p1Slot->extChromaSrv = std::shared_ptr<ID3D11ShaderResourceView>(
								zcSrv, [](ID3D11ShaderResourceView* s) { if (s != nullptr) s->Release(); });
							p1Slot->extChromaKeepAlive = rGpu.gpu.keepAlive;
							p1Slot->chromaW = srcTexA->params.w;
							p1Slot->chromaH = srcTexA->params.h;
							p1Slot->chromaNeutral = zcNeutral;
							outSrv = zcSrv;
							outCw = srcTexA->params.w;
							outCh = srcTexA->params.h;
							outNeutral = zcNeutral;
							outKeepAlive = rGpu.gpu.keepAlive;
							return true;
						}
					}

					ID3D11Texture2D* ringTex = nullptr;
					ID3D11ShaderResourceView* ringSrv = nullptr;
					float neutral = (sampleBits <= 8) ? (128.0f / 255.0f) : (32768.0f / 65535.0f);
					if (uploader_.AcquireChromaRingTarget(seq, targetW, targetH, neutral, ringTex, ringSrv))
					{
						if (!p13ChromaBridge_)
							p13ChromaBridge_ = std::make_unique<P13ChromaBridge>();
						if (p13ChromaBridge_->CopyPlChromaToTarget(
							static_cast<pl_log>(f.plLog), static_cast<pl_gpu>(f.plGpu),
							srcTexA, srcTexB, facts, targetW, targetH, ringTex, neutral))
						{
							if (!needCpuStage)
							{
								outSrv = ringSrv;
								outCw = targetW;
								outCh = targetH;
								outNeutral = neutral;
								return true;
							}
							int stW = 0, stH = 0;
							float stNeutral = neutral;
							if (uploader_.InspectAndStagePackedChromaSrv(f.context, seq, ringSrv, stW, stH, stNeutral))
							{
								outSrv = ringSrv;
								outCw = targetW;
								outCh = targetH;
								outNeutral = stNeutral;
								return true;
							}
						}
					}
				}
			}
		}

		if (memo->HasOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Cpu))
		{
			const VpSkeleton::AcquireResult rCpu = memo->Acquire(
				VpSkeleton::kP13SourceRing, seq, VpSkeleton::AcquireForm::Cpu, chromaVk);
			if (rCpu.Ok() && rCpu.cpu != nullptr && rCpu.cpuBytes > 0u)
			{
				const Vpv::Capture::SourcePlaneSet* cpuFacts = Vpv::Capture::SourcePlanes::FactsOf(rCpu);
				if (cpuFacts != nullptr && cpuFacts->repr.sys == PL_COLOR_SYSTEM_DOLBYVISION)
					return false;
				const int cw = (rCpu.gpu.width > 0u) ? static_cast<int>(rCpu.gpu.width) : targetW;
				const int ch = (rCpu.gpu.height > 0u) ? static_cast<int>(rCpu.gpu.height) : targetH;
				if (cw > 0 && ch > 0 && ((cw == targetW && ch == targetH) || (cw * 2 == targetW && ch * 2 == targetH)))
				{
					const size_t nC = static_cast<size_t>(cw) * static_cast<size_t>(ch);
					if (rCpu.cpuBytes == nC * 2u * sizeof(uint16_t))
					{
						const float neutral = 32768.0f / 65535.0f;
						const uint16_t* raw16 = reinterpret_cast<const uint16_t*>(rCpu.cpu);
						ID3D11ShaderResourceView* ringSrv = nullptr;
						if (uploader_.UploadPackedChromaSlot(f.context, seq, cw, ch, raw16, neutral, ringSrv))
						{
							auto cbBuf = std::make_shared<std::vector<float>>(nC);
							auto crBuf = std::make_shared<std::vector<float>>(nC);
							for (size_t i = 0; i < nC; ++i)
							{
								(*cbBuf)[i] = static_cast<float>(raw16[2u * i]) * (1.0f / 65535.0f) - neutral;
								(*crBuf)[i] = static_cast<float>(raw16[2u * i + 1u]) * (1.0f / 65535.0f) - neutral;
							}
							p1Slot->chromaW = cw;
							p1Slot->chromaH = ch;
							p1Slot->p1Cb = std::move(cbBuf);
							p1Slot->p1Cr = std::move(crBuf);
							outSrv = ringSrv;
							outCw = cw;
							outCh = ch;
							outNeutral = neutral;
							return true;
						}
					}
					else if (rCpu.cpuBytes == nC * 2u)
					{
						const float neutral = 128.0f / 255.0f;
						const unsigned char* rawB = static_cast<const unsigned char*>(rCpu.cpu);
						chromaUploadScratch_.resize(nC * 2u);
						auto cbBuf = std::make_shared<std::vector<float>>(nC);
						auto crBuf = std::make_shared<std::vector<float>>(nC);
						for (size_t i = 0; i < nC; ++i)
						{
							const unsigned int b0 = rawB[2u * i];
							const unsigned int b1 = rawB[2u * i + 1u];
							chromaUploadScratch_[2u * i] = static_cast<uint16_t>(b0 * 257u);
							chromaUploadScratch_[2u * i + 1u] = static_cast<uint16_t>(b1 * 257u);
							(*cbBuf)[i] = static_cast<float>(b0) * (1.0f / 255.0f) - neutral;
							(*crBuf)[i] = static_cast<float>(b1) * (1.0f / 255.0f) - neutral;
						}
						ID3D11ShaderResourceView* ringSrv = nullptr;
						if (uploader_.UploadPackedChromaSlot(f.context, seq, cw, ch, chromaUploadScratch_.data(), neutral, ringSrv))
						{
							p1Slot->chromaW = cw;
							p1Slot->chromaH = ch;
							p1Slot->p1Cb = std::move(cbBuf);
							p1Slot->p1Cr = std::move(crBuf);
							outSrv = ringSrv;
							outCw = cw;
							outCh = ch;
							outNeutral = neutral;
							return true;
						}
					}
				}
			}
		}
		return false;
	}

	void FastObjectHostConnection::HarvestCompletedWorkerResult(uint64_t targetSeq, uint32_t waitUs)
	{
		FastObjectTrackSet latest;
		bool haveLatest = false;
		std::shared_ptr<FastObjectAsyncWorker> worker = AcquireWorker();
		if (targetSeq != 0u && worker && worker->TryWaitForResolvedTrackSet(targetSeq, waitUs, latest) && latest.hasFrame)
			haveLatest = true;
		else if (worker && worker->TryGetLatestTrackSet(latest) && latest.hasFrame)
			haveLatest = true;

		if (haveLatest)
			localTrackSet_ = latest;

		{
			std::lock_guard<std::mutex> lock(snapshotMutex_);
			publishedTrackSet_ = localTrackSet_;
			hasPublishedTrackSet_ = localTrackSet_.hasFrame;
			if (localTrackSet_.hasFrame && localTrackSet_.frameIndex != 0u)
			{
				bool replaced = false;
				for (size_t i = 0; i < resolvedHistory_.size(); ++i)
				{
					if (resolvedHistory_[i].hasFrame && resolvedHistory_[i].frameIndex == localTrackSet_.frameIndex)
					{
						resolvedHistory_[i] = localTrackSet_;
						replaced = true;
						break;
					}
				}
				if (!replaced)
				{
					if (resolvedHistory_.size() < kResolvedHistorySlots)
					{
						resolvedHistory_.push_back(localTrackSet_);
					}
					else
					{
						for (size_t i = 0; i + 1u < resolvedHistory_.size(); ++i)
							resolvedHistory_[i] = resolvedHistory_[i + 1u];
						resolvedHistory_.back() = localTrackSet_;
					}
				}
			}
		}
	}

	void FastObjectHostConnection::PublishSnapshotAndStatus(
		const Config& cfg,
		uint64_t targetSeq,
		double dtFromPrevSec,
		const FallbackSync& syncFallback,
		bool skeletonMissing)
	{
		std::shared_ptr<FastObjectAsyncWorker> worker = AcquireWorker();
		// Bounded wait ONLY when targetSeq is already queued/executing as a pending resolve target in asyncWorker_
		// (0 ns wait if already resolved or not pending). Derived from quarter measured frame period,
		// capped at DelayBudget::kProcessingAllowanceMs (8 ms contract allowance) so the render thread never stalls (Rule 1).
		uint32_t waitUs = 0u;
		if (dtFromPrevSec > 0.0 && std::isfinite(dtFromPrevSec))
		{
			lastDtFromPrevSec_ = dtFromPrevSec;
			const double quarterFrameUs = 0.25 * dtFromPrevSec * 1e6;
			const double maxWaitUs = DelayBudget::kProcessingAllowanceMs * 1000.0;
			waitUs = static_cast<uint32_t>((std::min)(quarterFrameUs, maxWaitUs));
		}
		HarvestCompletedWorkerResult(targetSeq, waitUs);
		if (targetSeq != 0u && worker)
		{
			FastObjectTrackSet nextResolved;
			if (worker->TryGetResolvedTrackSet(targetSeq + 1u, nextResolved) &&
				nextResolved.hasFrame && nextResolved.frameIndex == targetSeq + 1u)
			{
				std::lock_guard<std::mutex> lock(snapshotMutex_);
				bool replaced = false;
				for (size_t i = 0; i < resolvedHistory_.size(); ++i)
				{
					if (resolvedHistory_[i].hasFrame && resolvedHistory_[i].frameIndex == nextResolved.frameIndex)
					{
						resolvedHistory_[i] = nextResolved;
						replaced = true;
						break;
					}
				}
				if (!replaced)
				{
					if (resolvedHistory_.size() < kResolvedHistorySlots)
					{
						resolvedHistory_.push_back(nextResolved);
					}
					else
					{
						for (size_t i = 0; i + 1u < resolvedHistory_.size(); ++i)
							resolvedHistory_[i] = resolvedHistory_[i + 1u];
						resolvedHistory_.back() = nextResolved;
					}
				}
			}
		}

		std::string line;
		if (localTrackSet_.hasFrame)
		{
			line = localTrackSet_.FormatStatus();
		}
		else if (skeletonMissing)
		{
			line = "fast_objects: paused (skeleton unavailable)";
		}
		else if (!gpuFailureReason_.empty())
		{
			line = "fast_objects: paused (gpu: " + gpuFailureReason_ + ")";
		}
		else
		{
			line = "fast_objects: warming up (waiting for shared frames)";
		}
		if (!gpuFailureReason_.empty() && line.find(gpuFailureReason_) == std::string::npos)
			line += " | gpu: " + gpuFailureReason_;
		if (cfg.enableChromaResidual && lastSubmitForcedLumaOnly_)
			line += ", luma-only host residual (P13 plane-2 chroma unavailable)";

		status_ = line;
		{
			std::lock_guard<std::mutex> lock(statusMutex_);
			if (statusShown_ != status_)
				statusShown_ = status_;
		}
		lastPublishedSkeletonMissing_ = skeletonMissing;

		if (syncFallback)
		{
			fallbacksSynced_ = true;
			for (const FallbackCatalog::Decision& d : FallbackDecisions(cfg, localTrackSet_))
				syncFallback(d);
			syncFallback(FallbackGpu(true, !gpuFailureReason_.empty(), gpuFailureReason_));
			const uint32_t drops = worker ? worker->QueueDrops() : 0u;
			const uint64_t curStagingDrops = gpu_.StagingDrops();
			const uint64_t stagingDrops = (curStagingDrops > baselineStagingDrops_)
				? (curStagingDrops - baselineStagingDrops_) : 0u;
			const bool asyncDegraded = skeletonMissing || drops > 0u || stagingDrops > 0u;
			std::string asyncWhy;
			if (skeletonMissing)
				asyncWhy = "skeleton external demand unavailable";
			else if (drops > 0u && stagingDrops > 0u)
				asyncWhy = "async Stage B worker dropped " + std::to_string(drops) +
					" job(s) and GPU staging dropped " + std::to_string(stagingDrops) + " frame(s)";
			else if (drops > 0u)
				asyncWhy = "async Stage B worker dropped " + std::to_string(drops) + " job(s)";
			else if (stagingDrops > 0u)
				asyncWhy = "GPU Stage A staging ring dropped " + std::to_string(stagingDrops) + " frame(s)";
			syncFallback(FallbackAsync(true, asyncDegraded, asyncWhy));
		}
	}

	bool FastObjectHostConnection::TrySubmitFrame(
		const Frame& f,
		const Config& cfg,
		Vpv::Skeleton::IExternalDemand* demand,
		bool gpuOk,
		uint64_t seq,
		bool isAhead,
		bool allowBidirectionalNext)
	{
		if (demand == nullptr || f.host == nullptr || seq == 0u)
			return false;

		const Vpv::Skeleton::FrameMemo fm = demand->MemoFor(f.host, seq);
		if (!fm.Valid())
			return false;

		auto hasP1Data = [](const CachedFrame* cf) -> bool {
			return cf != nullptr && (cf->p1LumaU16 != nullptr || cf->p1LumaSrv != nullptr);
		};
		CachedFrame* curP1 = StoreP1Frame(fm.memo.get(), seq, f.sourceWidth, f.sourceHeight, f.plGpu);
		if (!hasP1Data(curP1))
			return false;

		// Resolve prev / prev2 sequences (sequential seq-1 preferred for ahead frontier, observed history fallback).
		uint64_t prevSeq = (seq > 1u) ? (seq - 1u) : 0u;
		CachedFrame* prevP1 = prevSeq != 0u ? StoreP1Frame(fm.memo.get(), prevSeq, f.sourceWidth, f.sourceHeight, f.plGpu) : nullptr;
		if (!hasP1Data(prevP1) && prevSeq != 0u)
		{
			const Vpv::Skeleton::FrameMemo fmPrev = demand->MemoFor(f.host, prevSeq);
			if (fmPrev.Valid())
				prevP1 = StoreP1Frame(fmPrev.memo.get(), prevSeq, f.sourceWidth, f.sourceHeight, f.plGpu);
		}
		if (!hasP1Data(prevP1) && !isAhead && prevObservedSeq_ != 0u && prevObservedSeq_ < seq)
		{
			prevSeq = prevObservedSeq_;
			prevP1 = StoreP1Frame(fm.memo.get(), prevSeq, f.sourceWidth, f.sourceHeight, f.plGpu);
		}
		if (!hasP1Data(prevP1))
			return false;

		uint64_t nextCandidate = 0u;
		CachedFrame* nextP1 = nullptr;
		if (allowBidirectionalNext)
		{
			if (!isAhead && f.nextSeq != 0u && f.nextSeq != seq)
				nextCandidate = f.nextSeq;
			else if (fm.haveNext && fm.nextSeq != 0u && fm.nextSeq != seq)
				nextCandidate = fm.nextSeq;
			else
				nextCandidate = seq + 1u;

			nextP1 = StoreP1Frame(fm.memo.get(), nextCandidate, f.sourceWidth, f.sourceHeight, f.plGpu);
			if (!hasP1Data(nextP1))
			{
				const Vpv::Skeleton::FrameMemo fmNext = demand->MemoFor(f.host, nextCandidate);
				if (fmNext.Valid())
					nextP1 = StoreP1Frame(fmNext.memo.get(), nextCandidate, f.sourceWidth, f.sourceHeight, f.plGpu);
			}
		}

		// Ahead frontier frames strictly require a complete bidirectional (prev, cur, next) triplet.
		bool causalTwoBack = false;
		CachedFrame* thirdP1 = nullptr;
		uint64_t thirdSeq = 0u;
		uint64_t prev2Seq = 0u;
		if (hasP1Data(nextP1) &&
			nextP1->p1W == curP1->p1W && nextP1->p1H == curP1->p1H &&
			prevP1->p1W == curP1->p1W && prevP1->p1H == curP1->p1H)
		{
			causalTwoBack = false;
			thirdP1 = nextP1;
			thirdSeq = nextCandidate;
		}
		else if (!isAhead)
		{
			prev2Seq = (prevSeq > 1u && prevObservedSeq_ == prevSeq && prev2ObservedSeq_ != 0u && prev2ObservedSeq_ < prevSeq)
				? prev2ObservedSeq_
				: (prevSeq > 1u ? (prevSeq - 1u) : 0u);
			CachedFrame* prev2P1 = prev2Seq != 0u ? StoreP1Frame(fm.memo.get(), prev2Seq, f.sourceWidth, f.sourceHeight, f.plGpu) : nullptr;
			if (hasP1Data(prev2P1) &&
				prev2P1->p1W == curP1->p1W && prev2P1->p1H == curP1->p1H &&
				prevP1->p1W == curP1->p1W && prevP1->p1H == curP1->p1H)
			{
				causalTwoBack = true;
				thirdP1 = prev2P1;
				thirdSeq = prev2Seq;
			}
		}

		// Pre-queue kP10gGrainLevel GPU readback early for this sequence (and next if known).
		pl_log plLogHandle = static_cast<pl_log>(f.plLog);
		pl_gpu plGpuHandle = static_cast<pl_gpu>(f.plGpu);
		if (plGpuHandle != nullptr)
		{
			if (!p10gReader_)
				p10gReader_ = std::make_unique<P10gGpuReader>();
			p10gReader_->DrainReady();
			int tmpGw = 0, tmpGh = 0, tmpBits = cfg.lumaBitDepth;
			double tmpBlockPx = 16.0;
			(void)p10gReader_->QueueGpu(plLogHandle, plGpuHandle, fm.memo.get(), seq, f.resyncGeneration,
				cfg.lumaBitDepth, tmpGw, tmpGh, tmpBits, tmpBlockPx);
			if (nextCandidate != 0u)
			{
				(void)p10gReader_->QueueGpu(plLogHandle, plGpuHandle, fm.memo.get(), nextCandidate, f.resyncGeneration,
					cfg.lumaBitDepth, tmpGw, tmpGh, tmpBits, tmpBlockPx);
			}
			UpdateVramDeclaration();
		}

		if (!hasP1Data(thirdP1))
			return false;
		const bool allZeroCopyLuma = (prevP1->p1LumaSrv != nullptr && curP1->p1LumaSrv != nullptr && thirdP1->p1LumaSrv != nullptr);
		const bool allCpuLuma = (prevP1->p1LumaU16 != nullptr && curP1->p1LumaU16 != nullptr && thirdP1->p1LumaU16 != nullptr);
		if (!allZeroCopyLuma && !allCpuLuma)
			return false;

		// Acquire P4 scene facts + shared U7 CutFadeJudge::FadeFit for backward and forward pairs.
		Vpv::Skeleton::SceneFacts sf;
		(void)demand->SceneFactsOf(f.host, seq, sf);
		const bool sceneDiscontinuity = sf.valid && (sf.cut || sf.flash);

		CameraModel::Rect picture;
		const int srcW = curP1->srcW > 0 ? curP1->srcW : curP1->p1W * 2;
		const int srcH = curP1->srcH > 0 ? curP1->srcH : curP1->p1H * 2;
		if (sf.valid && sf.rectFound && sf.rectX1 > sf.rectX0 && sf.rectY1 > sf.rectY0)
		{
			picture.left = (std::max)(0, static_cast<int>(sf.rectX0 * 2u));
			picture.top = (std::max)(0, static_cast<int>(sf.rectY0 * 2u));
			picture.right = (std::min)(srcW, static_cast<int>(sf.rectX1 * 2u));
			picture.bottom = (std::min)(srcH, static_cast<int>(sf.rectY1 * 2u));
		}
		if (picture.Empty())
		{
			picture.left = 0;
			picture.top = 0;
			picture.right = srcW;
			picture.bottom = srcH;
		}

		const VpUnit::CutFadeJudge::FadeOut prevFadeFit = SharedU7FadeFit(sf, false);
		VpUnit::CutFadeJudge::FadeOut nextFadeFit;
		if (!causalTwoBack && thirdSeq != 0u)
		{
			Vpv::Skeleton::SceneFacts sfNext;
			if (demand->SceneFactsOf(f.host, thirdSeq, sfNext))
				nextFadeFit = SharedU7FadeFit(sfNext, true);
		}

		// Acquire shared camera records (P9 smoothed + P7 blocks).
		CameraModel::CameraMotion prevCam, secondCam;
		const bool havePrevCam = AcquireSharedCameraRecord(fm.memo.get(), seq, prevCam);
		const uint64_t secondCamTo = causalTwoBack ? prevSeq : thirdSeq;
		const uint64_t secondCamFrom = causalTwoBack ? prev2Seq : seq;
		bool haveSecondCam = AcquireSharedCameraRecord(fm.memo.get(), secondCamTo, secondCam);
		if (!haveSecondCam && secondCamTo != 0u)
		{
			const Vpv::Skeleton::FrameMemo fmSecond = demand->MemoFor(f.host, secondCamTo);
			if (fmSecond.Valid())
				haveSecondCam = AcquireSharedCameraRecord(fmSecond.memo.get(), secondCamTo, secondCam);
		}

		const double effDt = (havePrevCam && prevCam.pairSeconds > 0.0 && std::isfinite(prevCam.pairSeconds))
			? prevCam.pairSeconds
			: ((std::isfinite(f.dtFromPrevSec) && f.dtFromPrevSec > 0.0) ? f.dtFromPrevSec : 0.0);
		double effTimestampSec = std::isfinite(f.timestampSec) ? f.timestampSec : 0.0;
		if (isAhead && seq > f.seq && effDt > 0.0)
		{
			const double extrapolated = effTimestampSec + static_cast<double>(seq - f.seq) * effDt;
			if (std::isfinite(extrapolated))
				effTimestampSec = extrapolated;
		}
		if (hasLastSubmittedSeq_ && seq > lastSubmittedSeq_ && effDt > 0.0 && std::isfinite(lastSubmittedTimestampSec_))
		{
			const double minMonotonic = lastSubmittedTimestampSec_ + effDt;
			if (std::isfinite(minMonotonic) && effTimestampSec < minMonotonic)
				effTimestampSec = minMonotonic;
		}

		ResidualInput cpuIn;
		if (allCpuLuma)
		{
			cpuIn.lumaPrevU16 = prevP1->p1LumaU16->data();
			cpuIn.lumaCurU16 = curP1->p1LumaU16->data();
			cpuIn.lumaNextU16 = thirdP1->p1LumaU16->data();
		}
		cpuIn.width = curP1->p1W;
		cpuIn.height = curP1->p1H;
		cpuIn.sourceScale = (curP1->p1W > 0 && srcW > 0)
			? ((curP1->p1W == (srcW + 1) / 2 && curP1->p1H == (srcH + 1) / 2)
				? 2.0f
				: static_cast<float>(srcW) / static_cast<float>(curP1->p1W))
			: 2.0f;
		cpuIn.picture = picture;
		cpuIn.sceneDiscontinuity = sceneDiscontinuity;
		cpuIn.causalTwoBack = causalTwoBack;
		cpuIn.dtFromPrevSec = effDt;
		ApplyU7FadeToResidual(prevFadeFit, nextFadeFit, cpuIn);

		(void)ApplySharedCamera(
			havePrevCam ? &prevCam : nullptr, prevSeq, seq,
			haveSecondCam ? &secondCam : nullptr, secondCamFrom, secondCamTo,
			cpuIn);

		if (cpuIn.p7GridW > 0 && cpuIn.p7GridH > 0)
		{
			cpuIn.blockLabels = cpuIn.p7BlockLabels;
			cpuIn.blockExcluded = cpuIn.p7BlockExcluded;
			cpuIn.guardGridW = cpuIn.p7GridW;
			cpuIn.guardGridH = cpuIn.p7GridH;
			cpuIn.guardBlockSrcPx = cpuIn.p7BlockSrcPx;
		}

		// Acquire shared kP10gGrainLevel (CPU form if published, else production AcquireForm::Gpu via NativeCopyReadback).
		// Production strictly requires shared P10g noise; never enables private MAD evaluation stand-in.
		std::vector<float> grainVar;
		int grainW = 0, grainH = 0;
		double grainBlockPx = 16.0;
		int grainOriginSrcX = 0, grainOriginSrcY = 0;
		bool hasSharedNoise = AcquireSharedGrainVarianceCpu(
			fm.memo.get(), seq, srcW, srcH, picture, cfg.lumaBitDepth, static_cast<double>(cpuIn.sourceScale),
			grainVar, grainW, grainH, grainBlockPx, grainOriginSrcX, grainOriginSrcY);
		if (!hasSharedNoise && p10gReader_ && plGpuHandle != nullptr)
		{
			p10gReader_->DrainReady();
			int gpuGw = 0, gpuGh = 0, gpuBits = cfg.lumaBitDepth;
			double gpuBlockPx = 16.0;
			int gpuOx = 0, gpuOy = 0;
			const bool gpuP10gPublished = p10gReader_->QueueGpu(
				plLogHandle, plGpuHandle, fm.memo.get(), seq, f.resyncGeneration,
				cfg.lumaBitDepth, gpuGw, gpuGh, gpuBits, gpuBlockPx, &gpuOx, &gpuOy);
			if (const P10gGpuReader::CachedMap* exact = p10gReader_->FindCached(seq, f.resyncGeneration))
			{
				grainVar = exact->varNorm;
				grainW = exact->gridW;
				grainH = exact->gridH;
				grainBlockPx = exact->blockSrcPx;
				grainOriginSrcX = exact->originSrcX;
				grainOriginSrcY = exact->originSrcY;
				hasSharedNoise = true;
			}
			else if (gpuP10gPublished && !sceneDiscontinuity && prevSeq != 0u)
			{
				if (const P10gGpuReader::CachedMap* prevMap = p10gReader_->FindCached(prevSeq, f.resyncGeneration))
				{
					if (prevMap->gridW == gpuGw && prevMap->gridH == gpuGh && prevMap->sourceBits == gpuBits &&
						prevMap->originSrcX == gpuOx && prevMap->originSrcY == gpuOy)
					{
						grainVar = prevMap->varNorm;
						grainW = prevMap->gridW;
						grainH = prevMap->gridH;
						grainBlockPx = prevMap->blockSrcPx;
						grainOriginSrcX = prevMap->originSrcX;
						grainOriginSrcY = prevMap->originSrcY;
						hasSharedNoise = true;
					}
				}
			}
			UpdateVramDeclaration();
		}
		if (hasSharedNoise)
		{
			cpuIn.grainVarMap = grainVar.data();
			cpuIn.grainGridW = grainW;
			cpuIn.grainGridH = grainH;
			cpuIn.grainBlockSrcPx = grainBlockPx;
			cpuIn.grainOriginSrcX = static_cast<double>(grainOriginSrcX);
			cpuIn.grainOriginSrcY = static_cast<double>(grainOriginSrcY);
			cpuIn.uniformGrainSigma = -1.0;
		}

		const bool cameraUsable = cpuIn.camPrevUsable && cpuIn.camNextUsable;
		const bool pairValidForSeq = isAhead ? true : f.pairVectorsValid;
		const bool repeatForSeq = isAhead ? false : f.repeatOfPrevious;

		// Ahead frontier frames wait cleanly until all shared inputs (P7/P9 camera + P10g noise) are sealed,
		// rather than emitting a premature hard-abstain for a future frame still being computed by the lane.
		if (isAhead && !sceneDiscontinuity && (!cameraUsable || !hasSharedNoise || !(effDt > 0.0) || !gpuOk))
			return false;

		const bool hardAbstain = !pairValidForSeq || repeatForSeq || sceneDiscontinuity ||
			!cameraUsable || !hasSharedNoise || !(effDt > 0.0) || !gpuOk;

		if (hardAbstain)
		{
			// HIGH-2: Never let an ahead-frontier scene cut / hard-abstain overtake in-flight pre-cut GPU frames.
			// Drain ready readbacks first; if earlier GPU frames are still pending, wait until they retire in monotonic order.
			if (isAhead && gpu_.PendingCount() > 0)
			{
				DrainGpuReadbacks(cfg, f.context);
				if (gpu_.PendingCount() > 0)
					return false;
			}
			InvalidatePendingInFlightBefore(seq);

			AsyncStageBJob job;
			job.cfg = cfg;
			job.frameIndex = seq;
			job.timestampSec = effTimestampSec;
			job.dtFromPrevSec = effDt;
			job.resyncGeneration = f.resyncGeneration;
			job.pairVectorsValid = pairValidForSeq;
			job.repeatOfPrevious = repeatForSeq;
			job.camPrevToCur = cpuIn.camPrevToCur;
			job.camCurToNext = cpuIn.camCurToNext;
			job.camPrevUsable = cpuIn.camPrevUsable;
			job.camNextUsable = cpuIn.camNextUsable;
			job.camSigmaPx = cpuIn.camSigmaPx;
			job.picture = cpuIn.picture;
			job.width = cpuIn.width;
			job.height = cpuIn.height;
			job.sourceScale = cpuIn.sourceScale;
			job.sceneDiscontinuity = sceneDiscontinuity;
			job.causalTwoBack = causalTwoBack;
			job.hasSharedNoise = hasSharedNoise;
			job.stageAOk = false;
			if (!cameraUsable) job.stageA.abstainReason |= AbstainReason::NoUsableCamera;
			if (!hasSharedNoise) job.stageA.abstainReason |= AbstainReason::NoSharedNoise;
			if (sceneDiscontinuity) job.stageA.abstainReason |= AbstainReason::SceneDiscontinuity;
			if (causalTwoBack) job.stageA.abstainReason |= AbstainReason::CausalNoLookAhead;
			if (!pairValidForSeq) job.stageA.abstainReason |= AbstainReason::VectorsInvalid;
			if (repeatForSeq) job.stageA.abstainReason |= AbstainReason::RepeatFrame;
			if (!(effDt > 0.0)) job.stageA.abstainReason |= AbstainReason::UnknownPairDuration;
			job.doResolve = true;
			// F149: match the normal path (line 2897) so an earlier waiting frame is resolved cleanly
			// around cuts or bad pairs instead of being stranded behind seq.
			job.resolveTargetFrameIndex = (!causalTwoBack && hasPrevPushedToWorker_ && prevPushedToWorker_ < seq)
				? prevPushedToWorker_
				: seq;
			if (std::shared_ptr<FastObjectAsyncWorker> worker = AcquireWorker())
				(void)worker->SubmitStageBJob(job);
			prevPushedToWorker_ = seq;
			hasPrevPushedToWorker_ = true;
			lastSubmittedSeq_ = seq;
			hasLastSubmittedSeq_ = true;
			lastSubmittedTimestampSec_ = effTimestampSec;
			return true;
		}

		// M9 scheduler-to-GPU planner (Dormant P7 0 ms scout, Dormant Q4 luma heartbeat, Active 64x64 tiles).
		TrackerFrameInput planInput;
		planInput.frameIndex = seq;
		planInput.timestampSec = effTimestampSec;
		planInput.dtFromPrevSec = effDt;
		planInput.resyncGeneration = f.resyncGeneration;
		planInput.pairVectorsValid = pairValidForSeq;
		planInput.repeatOfPrevious = repeatForSeq;
		planInput.residual = cpuIn;

		GpuResidualInput planGpuIn;
		planGpuIn.width = cpuIn.width;
		planGpuIn.height = cpuIn.height;
		planGpuIn.sourceScale = cpuIn.sourceScale;
		if (!dispatchPlan_)
			dispatchPlan_ = std::make_unique<GpuDispatchPlan>();
		GpuDispatchPlan& plan = *dispatchPlan_;
		std::shared_ptr<FastObjectAsyncWorker> worker = AcquireWorker();
		const GpuDispatchAction action = worker
			? worker->ConfigureGpuInput(cfg, planInput, planGpuIn, plan)
			: GpuDispatchAction::ActiveFullFrame;

		if (action == GpuDispatchAction::SkipOff)
		{
			lastSubmittedSeq_ = seq;
			hasLastSubmittedSeq_ = true;
			lastSubmittedTimestampSec_ = effTimestampSec;
			return true;
		}

		if (action == GpuDispatchAction::ScoutP7OnlyNoGpu)
		{
			// Ensure strictly monotonic worker ingestion before bypassing GPU (never overtake an in-flight GPU pass).
			if (gpu_.PendingCount() > 0)
				DrainGpuReadbacks(cfg, f.context);
			if (gpu_.PendingCount() == 0)
			{
				AsyncStageBJob job;
				job.cfg = cfg;
				job.frameIndex = seq;
				job.timestampSec = effTimestampSec;
				job.dtFromPrevSec = effDt;
				job.resyncGeneration = f.resyncGeneration;
				job.pairVectorsValid = pairValidForSeq;
				job.repeatOfPrevious = repeatForSeq;
				job.camPrevToCur = cpuIn.camPrevToCur;
				job.camCurToNext = cpuIn.camCurToNext;
				job.camPrevUsable = cpuIn.camPrevUsable;
				job.camNextUsable = cpuIn.camNextUsable;
				job.camSigmaPx = cpuIn.camSigmaPx;
				job.picture = cpuIn.picture;
				job.width = cpuIn.width;
				job.height = cpuIn.height;
				job.sourceScale = cpuIn.sourceScale;
				job.sceneDiscontinuity = false;
				job.causalTwoBack = causalTwoBack;
				job.hasSharedNoise = hasSharedNoise;
				job.dormantP7ScoutNoGpu = true;
				job.p7Blocks = prevCam.blocks;
				job.stageAOk = true;
				job.doResolve = true;
				job.resolveTargetFrameIndex = (!causalTwoBack && hasPrevPushedToWorker_ && prevPushedToWorker_ < seq)
					? prevPushedToWorker_
					: seq;
				if (worker)
					(void)worker->SubmitStageBJob(job);
				prevPushedToWorker_ = seq;
				hasPrevPushedToWorker_ = true;
				lastSubmittedSeq_ = seq;
				hasLastSubmittedSeq_ = true;
				lastSubmittedTimestampSec_ = effTimestampSec;
				++dormantP7ScoutSkips_;
				return true;
			}
			// Earlier GPU frame still in flight: wait until next tick for ahead frames so ordering stays strictly monotonic.
			if (isAhead)
				return false;
		}

		// Never overflow the 3-slot GPU staging ring when advancing the ahead frontier.
		if (gpu_.PendingCount() >= FastObjectGpu::kStagingRingSlots)
		{
			DrainGpuReadbacks(cfg, f.context);
			if (gpu_.PendingCount() >= FastObjectGpu::kStagingRingSlots && isAhead)
				return false;
		}

		// Zero-copy kP1HalfLuma SRV binding when all 3 frames expose GPU SRVs (0 B private luma ring);
		// otherwise fall back cleanly to 3-slot rotating R16_UNORM UploadLumaRingU16 for CPU-backed producers/tests.
		GpuResidualInput gpuIn;
		std::string uploadWhy;
		if (allZeroCopyLuma)
		{
			if (!uploader_.UploadAuxMapsOnly(f.context, cfg, cpuIn, gpuIn, &uploadWhy))
			{
				gpuFailureReason_ = uploadWhy.empty() ? "FastObjectGpuUploader::UploadAuxMapsOnly failed" : uploadWhy;
				UpdateVramDeclaration();
				return false;
			}
			gpuIn.lumaPrevSrv = prevP1->p1LumaSrv;
			gpuIn.lumaCurSrv = curP1->p1LumaSrv;
			gpuIn.lumaNextSrv = thirdP1->p1LumaSrv;
		}
		else
		{
			if (!uploader_.UploadLumaRingU16(
				f.context, cfg, cpuIn,
				prevSeq, prevP1->p1LumaU16->data(),
				seq, curP1->p1LumaU16->data(),
				thirdSeq, thirdP1->p1LumaU16->data(),
				gpuIn, &uploadWhy))
			{
				gpuFailureReason_ = uploadWhy.empty() ? "FastObjectGpuUploader::UploadLumaRingU16 failed" : uploadWhy;
				UpdateVramDeclaration();
				return false;
			}
		}
		gpuIn.writeZMap = false;
		gpuIn.writeCellGrid = false;
		gpuIn.dormantCoarseMode = planGpuIn.dormantCoarseMode;

		// P13 (VariantKey{plane=2} packed RG16/RG8 CbCr with async CPU staging when !allZeroCopyLuma)
		// or P10c (planar Cb/Cr clean split when allZeroCopyLuma) chroma SRV binding.
		VpSkeleton::AcquireResult p10cPins[6];
		std::shared_ptr<void> chromaPin[3];
		bool chromaBound = false;
		int boundChromaW = 0;
		int boundChromaH = 0;
		const bool wantChroma = cfg.enableChromaResidual && !planGpuIn.dormantCoarseMode && !planGpuIn.forceLumaOnly;
		if (wantChroma && device_ != nullptr)
		{
			const bool needCpuChromaStage = !allZeroCopyLuma;
			ID3D11ShaderResourceView* cPrevSrv = nullptr;
			ID3D11ShaderResourceView* cCurSrv = nullptr;
			ID3D11ShaderResourceView* cNextSrv = nullptr;
			int cw0 = 0, ch0 = 0, cw1 = 0, ch1 = 0, cw2 = 0, ch2 = 0;
			float n0 = 0.5f, n1 = 0.5f, n2 = 0.5f;
			if (EnsureFrameChroma(f, demand, fm.memo.get(), prevSeq, prevP1, needCpuChromaStage, cPrevSrv, cw0, ch0, n0, chromaPin[0]) &&
				EnsureFrameChroma(f, demand, fm.memo.get(), seq, curP1, needCpuChromaStage, cCurSrv, cw1, ch1, n1, chromaPin[1]) &&
				EnsureFrameChroma(f, demand, fm.memo.get(), thirdSeq, thirdP1, needCpuChromaStage, cNextSrv, cw2, ch2, n2, chromaPin[2]) &&
				cPrevSrv != nullptr && cCurSrv != nullptr && cNextSrv != nullptr &&
				cw0 == cw1 && cw1 == cw2 && ch0 == ch1 && ch1 == ch2 &&
				std::fabs(n0 - n1) <= 1e-4f && std::fabs(n1 - n2) <= 1e-4f)
			{
				gpuIn.cbCrPrevSrv = cPrevSrv;
				gpuIn.cbCrCurSrv = cCurSrv;
				gpuIn.cbCrNextSrv = cNextSrv;
				gpuIn.chromaWidth = cw1;
				gpuIn.chromaHeight = ch1;
				gpuIn.packedChromaNeutral = n1;
				boundChromaW = cw1;
				boundChromaH = ch1;
				chromaBound = true;
			}
			else
			{
				chromaPin[0].reset();
				chromaPin[1].reset();
				chromaPin[2].reset();
			}

			// Fallback zero-copy path (only when allZeroCopyLuma so Stage A extracts directly from GPU cell summaries):
			// kP10cGrainSplitChroma planar Cb (plane=1) + Cr (plane=2) clean split textures.
			if (!chromaBound && allZeroCopyLuma && plGpuHandle != nullptr)
			{
				if (!zeroCopyBridge_)
					zeroCopyBridge_ = std::make_unique<ZeroCopySrvBridge>();
				auto memoOfSeq = [&](uint64_t s) -> VpSkeleton::SkeletonMemo*
				{
					if (s == seq) return fm.memo.get();
					const Vpv::Skeleton::FrameMemo fms = demand->MemoFor(f.host, s);
					return fms.Valid() ? fms.memo.get() : fm.memo.get();
				};
				const uint64_t cSeqs[3] = { prevSeq, seq, thirdSeq };
				ID3D11ShaderResourceView* cbSrvs[3] = { nullptr, nullptr, nullptr };
				ID3D11ShaderResourceView* crSrvs[3] = { nullptr, nullptr, nullptr };
				int p10Cw = 0, p10Ch = 0;
				float neutral = 0.0f;
				bool p10cOk = true;
				const int expCw = cpuIn.width;
				const int expCh = cpuIn.height;
				const double splitScale = (expCh > 0)
					? (static_cast<double>(RegionEvidence::BlockSizeFor(expCh)) / 16.0)
					: 1.0;
				const VpSkeleton::VariantKey cbKey = GrainSplit::Gpu::ChromaVariantFor(1, expCw, expCh, splitScale, cfg.lumaBitDepth);
				const VpSkeleton::VariantKey crKey = GrainSplit::Gpu::ChromaVariantFor(2, expCw, expCh, splitScale, cfg.lumaBitDepth);
				for (int k = 0; k < 3; ++k)
				{
					VpSkeleton::SkeletonMemo* m = memoOfSeq(cSeqs[k]);
					if (!m) { p10cOk = false; break; }
					p10cPins[k] = m->Acquire(VpSkeleton::kP10cGrainSplitChroma, cSeqs[k], VpSkeleton::AcquireForm::Gpu, cbKey);
					p10cPins[3 + k] = m->Acquire(VpSkeleton::kP10cGrainSplitChroma, cSeqs[k], VpSkeleton::AcquireForm::Gpu, crKey);
					if (!p10cPins[k].Ok() || !p10cPins[3 + k].Ok())
					{
						p10cOk = false;
						break;
					}
					const GrainSplit::Gpu::Frame* fCb = GrainSplit::Gpu::FrameOf(p10cPins[k]);
					const GrainSplit::Gpu::Frame* fCr = GrainSplit::Gpu::FrameOf(p10cPins[3 + k]);
					pl_tex tCb = (fCb != nullptr) ? fCb->split : nullptr;
					pl_tex tCr = (fCr != nullptr) ? fCr->split : nullptr;
					float nCb = 0.0f, nCr = 0.0f;
					cbSrvs[k] = tCb ? zeroCopyBridge_->SrvForPlTex(device_, plGpuHandle, tCb, 1, &nCb) : nullptr;
					crSrvs[k] = tCr ? zeroCopyBridge_->SrvForPlTex(device_, plGpuHandle, tCr, 1, &nCr) : nullptr;
					if (!cbSrvs[k] || !crSrvs[k] || tCb->params.w != tCr->params.w || tCb->params.h != tCr->params.h ||
						(k > 0 && (tCb->params.w != p10Cw || tCb->params.h != p10Ch)))
					{
						p10cOk = false;
						break;
					}
					p10Cw = tCb->params.w;
					p10Ch = tCb->params.h;
					neutral = nCb;
				}
				if (p10cOk && neutral == 0.0f)
				{
					gpuIn.cbPrevSrv = cbSrvs[0];
					gpuIn.cbCurSrv = cbSrvs[1];
					gpuIn.cbNextSrv = cbSrvs[2];
					gpuIn.crPrevSrv = crSrvs[0];
					gpuIn.crCurSrv = crSrvs[1];
					gpuIn.crNextSrv = crSrvs[2];
					gpuIn.chromaWidth = p10Cw;
					gpuIn.chromaHeight = p10Ch;
					gpuIn.packedChromaNeutral = 0.0f;
					boundChromaW = p10Cw;
					boundChromaH = p10Ch;
					chromaBound = true;
				}
				else
				{
					for (VpSkeleton::AcquireResult& pin : p10cPins)
						pin = VpSkeleton::AcquireResult{};
				}
			}
		}

		if (chromaBound)
		{
			gpuIn.forceLumaOnly = false;
			lastSubmitForcedLumaOnly_ = false;
		}
		else
		{
			if (wantChroma)
			{
				++chromaHostLumaOnlyForced_;
				lastSubmitForcedLumaOnly_ = true;
			}
			gpuIn.forceLumaOnly = true;
		}
		gpuIn.activeTiles = planGpuIn.activeTiles;
		gpuIn.activeTileCount = planGpuIn.activeTileCount;
		gpuIn.activeTileCap = planGpuIn.activeTileCap;
		gpuIn.totalRequestedTiles = planGpuIn.totalRequestedTiles;

		const uint64_t submissionToken = nextSubmissionToken_++;
		if (!gpu_.Submit(f.context, cfg, gpuIn, seq, submissionToken))
		{
			if (gpu_.LastFailure() != GpuFailure::None && gpu_.LastFailure() != GpuFailure::StagingFull)
			{
				gpuFailureReason_ = gpu_.LastError().empty()
					? std::string(GpuFailureText(gpu_.LastFailure()))
					: gpu_.LastError();
			}
			UpdateVramDeclaration();
			return false;
		}

		++gpuSubmissions_;
		gpuFailureReason_.clear();
		UpdateVramDeclaration();

		// Store zero-copy refcounted submission metadata for asynchronous GPU readback extraction & Stage B/B.5.
		InFlightSubmission* slot = AllocInFlightSlot(seq, submissionToken);
		slot->frameIndex = seq;
		slot->prevSeq = prevSeq;
		slot->thirdSeq = thirdSeq;
		slot->submissionToken = submissionToken;
		slot->submissionEpoch = submissionEpoch_;
		slot->causalTwoBack = causalTwoBack;
		slot->hasSharedNoise = hasSharedNoise;
		slot->justWokeFromP7Scout = (plan.dormantP7ScoutUsed &&
			(action == GpuDispatchAction::ActiveTileOnly || action == GpuDispatchAction::ActiveFullFrame));
		slot->dormantQ4Heartbeat = plan.dormantQ4Heartbeat;
		slot->timestampSec = effTimestampSec;
		slot->dtFromPrevSec = effDt;
		slot->resyncGeneration = f.resyncGeneration;
		slot->pairVectorsValid = pairValidForSeq;
		slot->repeatOfPrevious = repeatForSeq;
		slot->sceneDiscontinuity = sceneDiscontinuity;
		slot->p1W = cpuIn.width;
		slot->p1H = cpuIn.height;
		slot->sourceScale = cpuIn.sourceScale;
		slot->camPrevToCur = cpuIn.camPrevToCur;
		slot->camCurToNext = cpuIn.camCurToNext;
		slot->camPrevUsable = cpuIn.camPrevUsable;
		slot->camNextUsable = cpuIn.camNextUsable;
		slot->camSigmaPx = cpuIn.camSigmaPx;
		slot->picture = cpuIn.picture;
		slot->prevFadeFit = prevFadeFit;
		slot->nextFadeFit = nextFadeFit;
		slot->grainGridW = grainW;
		slot->grainGridH = grainH;
		slot->grainBlockSrcPx = grainBlockPx;
		if (hasSharedNoise)
		{
			if (!p10gReader_)
				p10gReader_ = std::make_unique<P10gGpuReader>();
			p10gReader_->SetInFlightOrigin(submissionToken, cpuIn.grainOriginSrcX, cpuIn.grainOriginSrcY);
		}
		slot->guardGridW = cpuIn.guardGridW;
		slot->guardGridH = cpuIn.guardGridH;
		slot->guardBlockSrcPx = cpuIn.guardBlockSrcPx;
		slot->allZeroCopyLuma = allZeroCopyLuma;
		slot->hasChroma = chromaBound;
		slot->chromaW = boundChromaW;
		slot->chromaH = boundChromaH;
		slot->chromaKeepAlive[0] = std::move(chromaPin[0]);
		slot->chromaKeepAlive[1] = std::move(chromaPin[1]);
		slot->chromaKeepAlive[2] = std::move(chromaPin[2]);
		for (int k = 0; k < 6; ++k)
			slot->zeroCopyChromaPins[k] = std::move(p10cPins[k]);
		slot->cbPrev = chromaBound ? prevP1->p1Cb : nullptr;
		slot->cbCur = chromaBound ? curP1->p1Cb : nullptr;
		slot->cbNext = chromaBound ? thirdP1->p1Cb : nullptr;
		slot->crPrev = chromaBound ? prevP1->p1Cr : nullptr;
		slot->crCur = chromaBound ? curP1->p1Cr : nullptr;
		slot->crNext = chromaBound ? thirdP1->p1Cr : nullptr;
		slot->lumaPrevU16 = prevP1->p1LumaU16;
		slot->lumaCurU16 = curP1->p1LumaU16;
		slot->lumaNextU16 = thirdP1->p1LumaU16;
		slot->p7Blocks = prevCam.blocks;
		slot->grainVar = std::move(grainVar);
		if (uploader_.LastGuardGrid() != nullptr && uploader_.LastGuardGridSize() > 0u)
		{
			slot->guardGrid.assign(
				uploader_.LastGuardGrid(),
				uploader_.LastGuardGrid() + uploader_.LastGuardGridSize());
		}
		else
		{
			slot->guardGrid.clear();
		}
		slot->valid = true;
		newestSubmittedFrame_ = seq;
		lastSubmittedSeq_ = seq;
		hasLastSubmittedSeq_ = true;
		lastSubmittedTimestampSec_ = effTimestampSec;

		// Poll once non-blocking after submit so completed GPU slots feed Stage B immediately.
		DrainGpuReadbacks(cfg, f.context);
		return true;
	}

	void FastObjectHostConnection::OnFrameLive(const Frame& f)
	{
		if (IsOffOrOriginal(f))
		{
			Release(f.syncFallback);
			return;
		}

		Config cfg = ConfigFromSettings(*f.settings);
		lastSourceBits_ = (f.sourceBits >= 8 && f.sourceBits <= 16) ? f.sourceBits : 10;
		cfg.lumaBitDepth = lastSourceBits_;
		if (!cfg.enabled || cfg.originalPathway)
		{
			Release(f.syncFallback);
			return;
		}

		// HIGH-1: Construct and publish asyncWorker_ under snapshotMutex_ BEFORE publishing active_ = true.
		std::shared_ptr<FastObjectAsyncWorker> worker;
		{
			std::lock_guard<std::mutex> lock(snapshotMutex_);
			if (!asyncWorker_)
				asyncWorker_ = std::make_shared<FastObjectAsyncWorker>();
			worker = asyncWorker_;
		}
		active_.store(true, std::memory_order_release);

		ID3D11DeviceContext* const sameDeviceContext = (device_ != nullptr && device_ == f.device) ? f.context : nullptr;

		// Session reset on source resolution change or resync epoch jump (clear published snapshots, MAD state, stale GPU slots & R16 ring immediately).
		if (f.sourceWidth > 0 && f.sourceHeight > 0 &&
			(lastSrcW_ != 0 && (lastSrcW_ != f.sourceWidth || lastSrcH_ != f.sourceHeight)))
		{
			ResetPipelineState(/*resetSession=*/true, sameDeviceContext);
		}
		if (f.sourceWidth > 0 && f.sourceHeight > 0)
		{
			lastSrcW_ = f.sourceWidth;
			lastSrcH_ = f.sourceHeight;
		}
		const bool seqMovedBackward = (hasLastRenderedSeq_ && f.seq != 0u && f.seq < lastRenderedSeq_);
		if ((hasResyncGen_ && f.resyncGeneration != lastResyncGen_) || seqMovedBackward)
		{
			ResetPipelineState(/*resetSession=*/false, sameDeviceContext);
		}
		lastResyncGen_ = f.resyncGeneration;
		hasResyncGen_ = true;

		Vpv::Skeleton::IExternalDemand* demand = f.demand != nullptr ? f.demand : Vpv::Skeleton::Demand();
		if (demand == nullptr || f.host == nullptr)
		{
			PublishSnapshotAndStatus(cfg, f.seq, f.dtFromPrevSec, f.syncFallback, /*skeletonMissing=*/true);
			return;
		}

		EnsureDemand(f, cfg, demand);
		if (worker && !worker->IsRunning())
			worker->Start();

		const std::string prevGpuFailure = gpuFailureReason_;
		bool gpuOk = EnsureGpu(f.device);
		if (gpuOk && f.context == nullptr)
		{
			// Rule 4: surface missing D3D11 immediate context visibly (never silent abstain).
			gpuFailureReason_ = "null D3D11 immediate context";
			gpuInitOrContextFailed_ = true;
			gpuOk = false;
		}
		else if (gpuOk)
		{
			gpuInitOrContextFailed_ = false;
		}
		// Freeze cadence repeats of an already-synced source frame before draining GPU readbacks or republishing status/fallbacks.
		if (f.repeatOfPrevious && hasLastRenderedSeq_ && f.seq == lastRenderedSeq_ && fallbacksSynced_ &&
			!lastPublishedSkeletonMissing_ && gpuOk && gpuFailureReason_ == prevGpuFailure)
			return;
		if (gpuOk)
			DrainGpuReadbacks(cfg, f.context);

		// Deduplicate repeated present calls of the same source sequence.
		if (f.seq == 0u || (hasLastRenderedSeq_ && f.seq == lastRenderedSeq_))
		{
			PublishSnapshotAndStatus(cfg, f.seq, f.dtFromPrevSec, f.syncFallback, /*skeletonMissing=*/false);
			return;
		}

		const Vpv::Skeleton::FrameMemo curFm = demand->MemoFor(f.host, f.seq);
		if (!curFm.Valid())
		{
			PublishSnapshotAndStatus(cfg, f.seq, f.dtFromPrevSec, f.syncFallback, /*skeletonMissing=*/false);
			return;
		}

		// Record observed render sequence history for causal two-back fallback & warm-up.
		if (f.seq != lastObservedSeq_)
		{
			prev2ObservedSeq_ = prevObservedSeq_;
			prevObservedSeq_ = lastObservedSeq_;
			lastObservedSeq_ = f.seq;
		}
		lastRenderedSeq_ = f.seq;
		hasLastRenderedSeq_ = true;

		// Cache current P1 frame immediately so warm-up frames 1..2 populate the cache cleanly.
		CachedFrame* curWarmP1 = StoreP1Frame(curFm.memo.get(), f.seq, f.sourceWidth, f.sourceHeight, f.plGpu);
		if (gpuOk && cfg.enableChromaResidual && curWarmP1 != nullptr &&
			localTrackSet_.mode != SchedulerMode::Dormant)
		{
			const bool warmNeedCpuStage = (curWarmP1->p1LumaSrv == nullptr);
			ID3D11ShaderResourceView* warmSrv = nullptr;
			int warmCw = 0, warmCh = 0;
			float warmNeutral = 0.5f;
			std::shared_ptr<void> warmPin;
			(void)EnsureFrameChroma(
				f, demand, curFm.memo.get(), f.seq, curWarmP1, warmNeedCpuStage,
				warmSrv, warmCw, warmCh, warmNeutral, warmPin);
			UpdateVramDeclaration();
		}

		// Query live Skeleton QueueWindowBoard for effective ahead compute depth (0 in Low-Latency / Competitive).
		// When look-ahead frames are queued (win.ahead > 0 or win.aheadCompute > 0), advance up to
		// max(min(win.aheadCompute, kAheadCeiling), min(win.ahead, kFastObjAheadNeed)) so TrackSetForFrame(f.seq) resolves without lag.
		uint16_t effAhead = 0u;
		const VpSkeleton::QueueWindowBoard* const board = f.windowBoard != nullptr
			? f.windowBoard
			: demand->WindowBoardOf(f.host);
		if (board != nullptr)
		{
			VpSkeleton::QueueWindow win;
			if (board->Read(&win))
			{
				const uint16_t cappedCompute = (std::min<uint16_t>)(win.aheadCompute, VpSkeleton::kAheadCeiling);
				const uint16_t cappedQueued = (std::min<uint16_t>)(win.ahead, kFastObjAheadNeed);
				effAhead = (std::max)(cappedCompute, cappedQueued);
			}
		}

		const uint64_t frontierMaxSeq = f.seq + static_cast<uint64_t>(effAhead);
		uint64_t nextSeq = hasLastSubmittedSeq_ ? (lastSubmittedSeq_ + 1u) : f.seq;
		if (nextSeq < f.seq)
			nextSeq = f.seq;

		// Advance submissions across the sealed ahead frontier up to min(highestSealed, f.seq + effAhead)
		// so frame (f.seq + 1) retires from GPU and resolves f.seq as Valid BEFORE PlanEntrance(f.seq) consumes it!
		const uint64_t subsBefore = gpuSubmissions_;
		for (uint64_t s = nextSeq; s <= frontierMaxSeq; ++s)
		{
			const bool isAhead = (s > f.seq);
			const bool allowBidir = isAhead || (effAhead > 0u) || (f.nextSeq != 0u && f.nextSeq != f.seq) ||
				(curFm.haveNext && curFm.nextSeq != 0u && curFm.nextSeq != f.seq);
			if (!TrySubmitFrame(f, cfg, demand, gpuOk, s, isAhead, allowBidir))
			{
				// On initial frame 1 (no prev frame 0), still allow the ahead frontier to start at s = 2 when sealed.
				if (!isAhead && effAhead > 0u && !hasLastSubmittedSeq_)
					continue;
				break;
			}
		}

		if (gpuOk)
		{
			if (gpuSubmissions_ > subsBefore)
				gpu_.Flush(f.context);
			DrainGpuReadbacks(cfg, f.context);
		}
		PublishSnapshotAndStatus(cfg, f.seq, f.dtFromPrevSec, f.syncFallback, /*skeletonMissing=*/false);
	}
uint64_t FastObjectHostConnection::P10gReadbacksDroppedOnReinit() const
{
	return p10gReader_ ? p10gReader_->pendingDroppedOnReinit : 0u;
}

uint64_t FastObjectHostConnection::P10gReadbackCreateFailures() const
{
	return p10gReader_ ? p10gReader_->readbackCreateFailures : 0u;
}

uint64_t FastObjectHostConnection::P10gReadbackStartFailures() const
{
	return p10gReader_ ? p10gReader_->readbackStartFailures : 0u;
}

uint64_t FastObjectHostConnection::P10gReadbackDrainFailures() const
{
	return p10gReader_ ? p10gReader_->readbackDrainFailures : 0u;
}

}
