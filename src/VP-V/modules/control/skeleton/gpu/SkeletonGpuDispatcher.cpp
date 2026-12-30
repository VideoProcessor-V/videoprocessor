// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the precompiled header (libplacebo + VP-V headers only).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/control/skeleton/gpu/SkeletonGpuDispatcher.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/GpuAttributionPl.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <DebugLog.h>

#include <algorithm>
#include <cmath>

namespace Vpv
{
	namespace Skeleton
	{
		using VpLaneProducts::GpuProductTextures;
		using VpLaneProducts::KernelContext;
		using VpSkeleton::Dims;
		using VpSkeleton::Node;
		using VpSkeleton::ProductId;

		namespace
		{
			uint64_t Mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x100000001B3ull; }

			bool CreateR16(pl_gpu gpu, pl_tex& tex, int w, int h, bool readable, std::string& why)
			{
				const pl_fmt fmt = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16);
				if (!fmt)
				{
					why = "the device has no sampleable and storable 16-bit single-channel texture format for the tap plane";
					return false;
				}
				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = fmt;
				tp.sampleable = true;
				tp.storable = true;
				tp.host_writable = true;
				tp.host_readable = readable && (fmt->caps & PL_FMT_CAP_HOST_READABLE) != 0;   // only what the format supports
				if (pl_tex_recreate(gpu, &tex, &tp))
					return true;
				why = std::string("the GPU refused the tap plane texture ") + std::to_string(w) + "x" + std::to_string(h) + " " +
					(fmt->name ? fmt->name : "?") + (tp.host_readable ? " (host readable)" : "");
				return false;
			}

			pl_tex CreateWarmUpScratchTex(pl_gpu gpu, pl_fmt fmt, int w, int h, bool storable, const void* initData)
			{
				if (!gpu || !fmt || w <= 0 || h <= 0)
					return nullptr;
				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = fmt;
				tp.sampleable = true;
				tp.storable = storable;
				tp.initial_data = initData;
				return pl_tex_create(gpu, &tp);
			}

			RegionEvidence::Rect ResolveActivePictureRect(
				const void* boundHost,
				uint64_t seq,
				const VpLaneProducts::GpuInput* p4,
				int w,
				int h)
			{
				const void* const threadHost = Vpv::Hub::ThisThreadFrame().host;
				const void* const host = (threadHost != nullptr) ? threadHost : boundHost;
				if (host != nullptr && seq != 0 && w > 0 && h > 0)
				{
					const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> sp =
						Vpv::Capture::SourcePlanes::Find(host, seq);
					// TG-X03: only trust sp->crop when it belongs specifically to this queued frame seq.
					if (sp && sp->hasCropRecord && std::isfinite(sp->crop.x0) && std::isfinite(sp->crop.y0) &&
						std::isfinite(sp->crop.x1) && std::isfinite(sp->crop.y1) &&
						sp->crop.x1 > sp->crop.x0 && sp->crop.y1 > sp->crop.y0 &&
						static_cast<double>(sp->crop.x0) >= -1.0 && static_cast<double>(sp->crop.y0) >= -1.0 &&
						static_cast<double>(sp->crop.x1) <= static_cast<double>(w) + 1.0 &&
						static_cast<double>(sp->crop.y1) <= static_cast<double>(h) + 1.0)
					{
						const int ax0 = static_cast<int>(std::floor(static_cast<double>(sp->crop.x0) + 1e-6));
						const int ay0 = static_cast<int>(std::floor(static_cast<double>(sp->crop.y0) + 1e-6));
						const int ax1 = static_cast<int>(std::ceil(static_cast<double>(sp->crop.x1) - 1e-6));
						const int ay1 = static_cast<int>(std::ceil(static_cast<double>(sp->crop.y1) - 1e-6));
						// F88: a whole-frame crop means "unknown" (uncropped raster) so P4 black-bar detection
						// is consulted instead of treating encoded letterbox/pillarbox bars as active picture.
						const bool isWholeFrame = (ax0 == 0 && ay0 == 0 && ax1 == w && ay1 == h);
						if (!isWholeFrame && ax0 >= 0 && ay0 >= 0 && ax1 <= w && ay1 <= h && ax1 > ax0 && ay1 > ay0)
						{
							RegionEvidence::Rect r;
							r.left = ax0;
							r.top = ay0;
							r.right = ax1;
							r.bottom = ay1;
							return r;
						}
					}
				}
				// S2 (F88): PictureFromStats gates on the shared SourceStats::IsValidBarRect bar-form
				// and >=50% area validator (same law as CutFadeJudge S1), falling back to full frame
				// in dark scenes or title cards so block statistics never track a shrinking lit island.
				return VpLaneProducts::PictureFromStats(p4 && !p4->missing ? p4->cpu : nullptr,
					p4 ? p4->cpuBytes : 0u, w, h);
			}
		}

		namespace
		{
			// A9: track whether "skeleton tap ring" was ever engaged for a dispatcher instance so Fallbacks()
			// never pushes an idle Released entry when unengaged, while emitting Released once on engaged -> clear.
			std::mutex g_tapRingEngagedMutex;
			std::vector<const SkeletonGpuDispatcher*> g_tapRingEngaged;

			void MarkTapRingEngaged(const SkeletonGpuDispatcher* self)
			{
				std::lock_guard<std::mutex> lk(g_tapRingEngagedMutex);
				if (std::find(g_tapRingEngaged.begin(), g_tapRingEngaged.end(), self) == g_tapRingEngaged.end())
					g_tapRingEngaged.push_back(self);
			}

			bool ConsumeTapRingEngaged(const SkeletonGpuDispatcher* self)
			{
				std::lock_guard<std::mutex> lk(g_tapRingEngagedMutex);
				const auto it = std::find(g_tapRingEngaged.begin(), g_tapRingEngaged.end(), self);
				if (it == g_tapRingEngaged.end())
					return false;
				g_tapRingEngaged.erase(it);
				return true;
			}
		}

		SkeletonGpuDispatcher::SkeletonGpuDispatcher(pl_gpu gpu, bool hostReadable)
			: m_gpu(gpu), m_texPool(std::make_shared<TexPool>(gpu, hostReadable)), m_taps(kTapRing)
		{
			if (m_gpu)
				m_dispatch = pl_dispatch_create(m_gpu->log, m_gpu);
			WatchAttributionIfEnabled();
		}

		SkeletonGpuDispatcher::~SkeletonGpuDispatcher()
		{
			Release();
			if (m_texPool)
			{
				// W23-REG-L1: drain any retired textures freed during Release() before marking the pool abandoned.
				// Any external Acquire keepAlive still surviving past ~SkeletonGpuDispatcher must never invoke
				// libplacebo on a destroyed/gone device.
				for (;;)
				{
					std::vector<std::unique_ptr<GpuProductTextures>> dead;
					{
						std::lock_guard<std::mutex> lk(m_texPool->mutex);
						if (m_texPool->retired.empty())
						{
							m_texPool->backend.gpu = nullptr;
							m_texPool->abandoned = true;
							break;
						}
						dead.swap(m_texPool->retired);
					}
					dead.clear();
				}
			}
			if (m_dispatch)
				pl_dispatch_destroy(&m_dispatch);
			ConsumeTapRingEngaged(this);
		}

		void SkeletonGpuDispatcher::WatchAttributionIfEnabled()
		{
			if (!m_attributionWatched && m_dispatch != nullptr && ::ComputeOnce::Enabled())
			{
				GpuAttribution::Watch(m_dispatch, "lane_gpu");
				m_attributionWatched = true;
			}
		}

		std::shared_ptr<GpuProductTextures> SkeletonGpuDispatcher::MakeProductTextures()
		{
			const std::shared_ptr<TexPool> pool = m_texPool;
			GpuProductTextures* raw = new GpuProductTextures(pool->backend);
			return std::shared_ptr<GpuProductTextures>(raw, [pool](GpuProductTextures* p) {
				if (!p)
					return;
				std::lock_guard<std::mutex> lk(pool->mutex);
				if (pool->abandoned)
				{
					// backend.gpu is nullptr: free CPU wrapper without touching libplacebo.
					delete p;
					return;
				}
				pool->retired.emplace_back(p);
			});
		}

		void SkeletonGpuDispatcher::DrainRetiredTextures()
		{
			if (!m_texPool)
				return;
			std::vector<std::unique_ptr<GpuProductTextures>> dead;
			{
				std::lock_guard<std::mutex> lk(m_texPool->mutex);
				dead.swap(m_texPool->retired);
			}
			for (const std::unique_ptr<GpuProductTextures>& texSet : dead)
			{
				if (!texSet)
					continue;
				const size_t terms = texSet->TermCount();
				for (const auto& k : m_kernels)
				{
					if (!k)
						continue;
					for (size_t r = 0; r < texSet->RingBuffers(); ++r)
						for (size_t t = 0; t < terms; ++t)
							if (const pl_tex h = texSet->Ring(r, t))
								k->OnTextureReleased(h);
					for (size_t l = 0; l < texSet->LiveBuffers(); ++l)
						for (size_t t = 0; t < terms; ++t)
							if (const pl_tex h = texSet->Live(l, t))
								k->OnTextureReleased(h);
				}
			}
			// Destroy outside lock on render thread (GPU-legal phase).
			dead.clear();
		}

		void SkeletonGpuDispatcher::AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel> kernel)
		{
			if (kernel)
			{
				kernel->SetStaticTextures(&m_statics);
				m_kernels.push_back(std::move(kernel));
			}
		}

		VpLaneProducts::IProductKernel* SkeletonGpuDispatcher::KernelOf(ProductId id) const
		{
			for (const auto& k : m_kernels)
				if (k->Product() == id)
					return k.get();
			return nullptr;
		}

		bool SkeletonGpuDispatcher::Fail(const std::string& why)
		{
			m_error = why;
			++m_counters.failures;
			return false;
		}

		bool SkeletonGpuDispatcher::GpuCodingEvidenceDemand(const VpSkeleton::Graph& graph, const VpSkeleton::TierPlan& plan)
		{
			const VpSkeleton::TierEntry* entry = plan.Find(VpSkeleton::kCodingEvidence);
			if (entry == nullptr || entry->backend != VpSkeleton::Backend::GpuCompute)
				return false;
			return graph.Has(VpSkeleton::kCodingEvidence);
		}

		bool SkeletonGpuDispatcher::GpuQualityPatternSummaryDemand(const VpSkeleton::Graph& graph, const VpSkeleton::TierPlan& plan)
		{
			if (!GpuCodingEvidenceDemand(graph, plan))
				return false;
			for (const Node& n : graph.nodes)
				if (n.id == VpSkeleton::kQualityPattern || n.id == VpSkeleton::kQualityPatternCausal)
					return true;
			return false;
		}

		std::vector<std::string> SkeletonGpuDispatcher::StatusNotes() const
		{
			std::vector<std::string> out;
			for (const auto& k : m_kernels)
			{
				const std::string note = k->StatusNote();
				if (!note.empty())
					out.push_back(note);
			}
			return out;
		}

		bool SkeletonGpuDispatcher::Configure(const VpSkeleton::Graph& graph, const VpSkeleton::Registry& reg,
			const VpSkeleton::TierPlan& plan, Dims dims, uint32_t settingsGen, bool oldJobsJoined,
			const std::vector<std::pair<VpSkeleton::ProductId, uint64_t>>* carriedSlots,
			std::vector<std::pair<VpSkeleton::ProductId, uint64_t>>* uncarriedOut)
		{
			std::vector<uint8_t> carriedOk(carriedSlots != nullptr ? carriedSlots->size() : size_t(0), uint8_t(0));
			auto flushUncarried = [&]() {
				if (uncarriedOut == nullptr || carriedSlots == nullptr)
					return;
				for (size_t i = 0; i < carriedSlots->size(); ++i)
					if (carriedOk[i] == 0)
						uncarriedOut->push_back((*carriedSlots)[i]);
			};
			if (!Valid())
			{
				flushUncarried();
				return Fail("no GPU device for the analysis products");
			}
			if (VpLaneProducts::IProductKernel* p11 = KernelOf(VpSkeleton::kP11RegionBlockStats))
			{
				const bool p16Wanted = GpuCodingEvidenceDemand(graph, plan);
				const bool summaryWanted = GpuQualityPatternSummaryDemand(graph, plan)
					|| (p16Wanted && m_host != nullptr
						&& VpUnit::CodingEvidence::SummaryRegistry::Instance().ForensicWanted(m_host));
				p11->SetOptionalOutputDemand(p16Wanted);
				p11->SetSummaryDemand(summaryWanted);
			}
			auto sameLayout = [](const VpSkeleton::ProductTexLayout& a, const VpSkeleton::ProductTexLayout& b) -> bool {
				if (a.terms.size() != b.terms.size())
					return false;
				for (size_t i = 0; i < a.terms.size(); ++i)
					if (a.terms[i].shift != b.terms[i].shift || a.terms[i].fmt != b.terms[i].fmt
						|| a.terms[i].absW != b.terms[i].absW || a.terms[i].absH != b.terms[i].absH)
						return false;
				return true;
			};
			uint64_t key = Mix(Mix(0xCBF29CE484222325ull, dims.width), dims.height);
			size_t maxGpuRing = 0;
			bool allAllocated = true;
			for (const Node& n : graph.nodes)
				if (n.backend == VpSkeleton::Backend::GpuCompute)
					if (VpLaneProducts::IProductKernel* k = KernelOf(n.id))
					{
						key = Mix(Mix(Mix(Mix(key, n.id), n.ring), n.livePool), plan.Laned(n.id) ? 1u : 0u);
						const VpSkeleton::ProductTexLayout wantLayout = k->Layout(dims);
						key = Mix(key, wantLayout.terms.size());
						for (const auto& t : wantLayout.terms)
							key = Mix(Mix(Mix(Mix(key, uint64_t(uint32_t(t.shift))), uint64_t(t.fmt)), t.absW), t.absH);
						if (plan.Laned(n.id) && size_t(n.ring) > maxGpuRing)
							maxGpuRing = size_t(n.ring);
						const auto pit = m_products.find(n.id);
						if (pit == m_products.end() || !pit->second.tex || !pit->second.refusal.empty())
							allAllocated = false;
					}
			// W23-SK-H2: size the tap ring from the backing lane-lead depth (at least kTapRing, capped at kMaxTapRing)
			// so chunked P10 taps never evict an in-flight frame prematurely.
			const TapSlotRequirement tapReq = ComputeRequiredTapSlots(/*gapAhead=*/true, maxGpuRing);
			if (tapReq.exceedsMax)
			{
				m_tapRingClampNote = "required tap ring (" + std::to_string(tapReq.raw) +
					") exceeds kMaxTapRing (" + std::to_string(kMaxTapRing) +
					"); clamping to " + std::to_string(tapReq.slots);
				MarkTapRingEngaged(this);
				DebugLog::Log("SkeletonGpuDispatcher: %s", m_tapRingClampNote.c_str()); // VPV-FALLBACK skeleton tap ring: reported via Fallbacks()
			}
			else
			{
				m_tapRingClampNote.clear();
			}
			const size_t wantTaps = tapReq.slots;
			const bool sizeChanged = dims.width != m_dims.width || dims.height != m_dims.height;
			if (!sizeChanged && key == m_graphKey && settingsGen == m_settingsGen && !m_products.empty() && allAllocated && m_taps.size() == wantTaps)
			{
				if (carriedSlots != nullptr)
				{
					for (size_t i = 0; i < carriedSlots->size(); ++i)
					{
						const auto pit = m_products.find((*carriedSlots)[i].first);
						if (pit != m_products.end() && pit->second.tex && pit->second.tex->Laned() && pit->second.refusal.empty())
							carriedOk[i] = 1;
					}
					flushUncarried();
				}
				const uint64_t warmKey = ComputeWarmUpKey(dims);
				if (m_warmedGpu == m_gpu && m_warmedKey == warmKey)
					return true;
				return WarmUpConfiguredShaders(dims, warmKey);
			}
			const bool rebuildTextures = sizeChanged || key != m_graphKey || m_products.empty() || !allAllocated;
			bool ok = true;
			if (rebuildTextures)
			{
				NotePeakBytes();
				// K#12 (PERF-6) + W23-SK-B1: an old product's texture is dropped here, before replacements are allocated, so peak VRAM
				// stays <= max(old, new). When an external Acquire reader still holds its keepAlive (use_count > 1) or the old jobs are
				// not joined, it moves to m_graveyard so its pl_tex stays valid until released.
				auto releaseOldProduct = [&](ProductState& oldPs) {
					if (oldPs.tex)
					{
						if (oldJobsJoined && oldPs.tex.use_count() == 1)
						{
							oldPs.tex.reset();
							++m_counters.releasesDone;
						}
						else
						{
							m_graveyard.push_back(std::move(oldPs.tex));
							++m_counters.releasesQueued;
						}
					}
					if (oldPs.timer)
						pl_timer_destroy(m_gpu, &oldPs.timer);
				};

				std::map<ProductId, ProductState> oldProducts = std::move(m_products);
				m_products.clear();
				if (oldJobsJoined)
					FlushReleases();

				// Release removed products (or all products on sizeChanged) before allocating replacements
				// so peak VRAM stays <= max(old, new) whenever no carried slots need a 1:1 blit.
				if (sizeChanged)
				{
					for (auto& kv : oldProducts)
						releaseOldProduct(kv.second);
					oldProducts.clear();
					if (oldJobsJoined)
						DrainRetiredTextures();
				}

				for (const Node& n : graph.nodes)
				{
					if (n.backend != VpSkeleton::Backend::GpuCompute)
						continue;
					VpLaneProducts::IProductKernel* k = KernelOf(n.id);
					if (!k)
						continue;
					auto oldIt = oldProducts.find(n.id);
					const bool wantLaned = plan.Laned(n.id);
					const size_t wantRing = wantLaned ? size_t(n.ring) : 0u;
					const size_t wantLive = size_t(n.livePool);
					const VpSkeleton::ProductTexLayout wantLayout = k->Layout(dims);
					const bool canReuseInPlace = !sizeChanged && oldIt != oldProducts.end() && oldIt->second.tex
						&& oldIt->second.tex->Laned() == wantLaned
						&& oldIt->second.tex->RingBuffers() == wantRing
						&& oldIt->second.tex->LiveBuffers() == wantLive
						&& sameLayout(oldIt->second.tex->Layout(), wantLayout);
					if (canReuseInPlace)
					{
						ProductState& ps = m_products[n.id];
						ps = std::move(oldIt->second);
						ps.refusal.clear();
						ps.history = n.history;
						oldProducts.erase(oldIt);
						if (carriedSlots != nullptr && wantLaned)
						{
							for (size_t i = 0; i < carriedSlots->size(); ++i)
								if ((*carriedSlots)[i].first == n.id)
									carriedOk[i] = 1;
						}
						continue;
					}

					std::vector<size_t> carriedIndices;
					if (!sizeChanged && carriedSlots != nullptr && wantLaned)
					{
						for (size_t i = 0; i < carriedSlots->size(); ++i)
							if ((*carriedSlots)[i].first == n.id)
								carriedIndices.push_back(i);
					}

					ProductState& ps = m_products[n.id];
					ps.history = n.history;
					// W23-SK-M2: preserve the measured per-product GPU cost across same-dims graph re-plans so the gap scheduler
					// never loses its measured cost history on non-size reconfigures.
					if (!sizeChanged && oldIt != oldProducts.end())
					{
						ps.cost = oldIt->second.cost;
						ps.lastNs = oldIt->second.lastNs;
					}
					if (carriedIndices.empty() && oldJobsJoined && oldIt != oldProducts.end())
					{
						releaseOldProduct(oldIt->second);
						oldProducts.erase(oldIt);
						oldIt = oldProducts.end();
						DrainRetiredTextures();
					}

					ps.tex = MakeProductTextures();
					m_texPool->backend.lastError.clear();
					if (!ps.tex->Allocate(n, reg.Get(n.id), wantLayout, dims, plan))
					{
						ps.refusal = ps.tex->LastRefusal().empty()
							? std::string("video memory could not be allocated: ") + (m_texPool->backend.lastError.empty() ? "unknown reason" : m_texPool->backend.lastError)
							: ps.tex->LastRefusal();
						ps.tex.reset();
						if (oldIt != oldProducts.end())
						{
							releaseOldProduct(oldIt->second);
							oldProducts.erase(oldIt);
							oldIt = oldProducts.end();
						}
						DrainRetiredTextures();
						ok = false;
						continue;
					}
					if (!carriedIndices.empty())
					{
						const bool haveOld = oldIt != oldProducts.end() && oldIt->second.tex
							&& oldIt->second.tex->Laned() && oldIt->second.tex->RingBuffers() > 0;
						const size_t oldRing = haveOld ? oldIt->second.tex->RingBuffers() : 0u;
						const size_t newRing = ps.tex->RingBuffers();
						const size_t oldTerms = haveOld ? oldIt->second.tex->TermCount() : 0u;
						const size_t newTerms = ps.tex->TermCount();
						bool carryFailed = false;
						for (size_t ci : carriedIndices)
						{
							const uint64_t seq = (*carriedSlots)[ci].second;
							bool slotCopied = haveOld && oldRing > 0 && newRing > 0 && oldTerms == newTerms && newTerms > 0;
							if (slotCopied)
							{
								const size_t oldSlot = size_t(seq % oldRing);
								const size_t newSlot = size_t(seq % newRing);
								for (size_t t = 0; t < newTerms; ++t)
								{
									const pl_tex src = oldIt->second.tex->Ring(oldSlot, t);
									const pl_tex dst = ps.tex->Ring(newSlot, t);
									if (!src || !dst || !src->params.blit_src || !dst->params.blit_dst
										|| src->params.w != dst->params.w || src->params.h != dst->params.h
										|| src->params.format != dst->params.format)
									{
										slotCopied = false;
										break;
									}
									pl_tex_blit_params bp{};
									bp.src = src;
									bp.dst = dst;
									bp.src_rc = { 0, 0, 0, src->params.w, src->params.h, 1 };
									bp.dst_rc = { 0, 0, 0, dst->params.w, dst->params.h, 1 };
									bp.sample_mode = PL_TEX_SAMPLE_NEAREST;
									pl_tex_blit(m_gpu, &bp);
									k->OnSlotBlitted(t, src, dst);
								}
							}
							if (slotCopied)
							{
								carriedOk[ci] = 1;
							}
							else
							{
								carryFailed = true;
							}
						}
						if (carryFailed)
						{
							ps.refusal = "carried GPU slot could not be blitted (non-blittable or incompatible texture)";
							Fail(ps.refusal);
							ok = false;
						}
					}
					if (oldIt != oldProducts.end())
					{
						releaseOldProduct(oldIt->second);
						oldProducts.erase(oldIt);
						oldIt = oldProducts.end();
						if (oldJobsJoined)
							DrainRetiredTextures();
					}
					++m_counters.allocations;
					NotePeakBytes();
					ps.timer = pl_timer_create(m_gpu);
				}

				for (auto& kv : oldProducts)
					releaseOldProduct(kv.second);
				oldProducts.clear();
				if (oldJobsJoined)
					DrainRetiredTextures();
			}
			else if (!sizeChanged && carriedSlots != nullptr)
			{
				for (size_t i = 0; i < carriedSlots->size(); ++i)
				{
					const auto pit = m_products.find((*carriedSlots)[i].first);
					if (pit != m_products.end() && pit->second.tex && pit->second.tex->Laned() && pit->second.refusal.empty())
						carriedOk[i] = 1;
				}
			}
			if (sizeChanged)
			{
				for (Tap& t : m_taps)
				{
					t.used = false;
					t.pinned = false;
					if (t.tap)
						pl_tex_destroy(m_gpu, &t.tap);
					if (t.extended)
						pl_tex_destroy(m_gpu, &t.extended);
				}
				m_dims = dims;
			}
			if (rebuildTextures && oldJobsJoined)
			{
				for (Tap& t : m_taps)
					t.pinned = false;
			}
			if (m_taps.size() != wantTaps)
			{
				if (wantTaps < m_taps.size())
				{
					// W23-REG-M1: preserve any in-flight pinned taps by partitioning pinned first; never destroy a pinned tap.
					size_t pinnedCount = 0;
					for (const Tap& t : m_taps)
						if (t.pinned)
							++pinnedCount;
					const size_t keepCount = (std::max)(wantTaps, pinnedCount);
					std::stable_partition(m_taps.begin(), m_taps.end(), [](const Tap& t) { return t.pinned; });
					for (size_t i = keepCount; i < m_taps.size(); ++i)
					{
						if (m_taps[i].tap)
							pl_tex_destroy(m_gpu, &m_taps[i].tap);
						if (m_taps[i].extended)
							pl_tex_destroy(m_gpu, &m_taps[i].extended);
					}
					m_taps.resize(keepCount);
				}
				else
					m_taps.resize(wantTaps);
			}
			for (const auto& k : m_kernels)
				if (m_products.count(k->Product()) != 0 && !k->Prepare(m_gpu, m_dispatch, dims))
				{
					ProductState& ps = m_products[k->Product()];
					ps.refusal = "preparation failed: " + k->LastError();
					// W23-SK-M2 / B1: account for released textures cleanly on Prepare() failure.
					if (ps.tex)
					{
						if (!oldJobsJoined || ps.tex.use_count() > 1)
						{
							m_graveyard.push_back(std::move(ps.tex));
							++m_counters.releasesQueued;
						}
						else
						{
							ps.tex.reset();
							DrainRetiredTextures();
							++m_counters.releasesDone;
						}
					}
					if (ps.timer && m_gpu)
						pl_timer_destroy(m_gpu, &ps.timer);
					if (carriedSlots != nullptr)
					{
						for (size_t i = 0; i < carriedSlots->size(); ++i)
							if ((*carriedSlots)[i].first == k->Product())
								carriedOk[i] = 0;
					}
					ok = false;
				}
			if (dims.width > 0 && dims.height > 0 && !m_products.empty())
			{
				const uint64_t warmKey = ComputeWarmUpKey(dims);
				if (m_warmedGpu != m_gpu || m_warmedKey != warmKey)
				{
					if (!WarmUpConfiguredShaders(dims, warmKey))
						ok = false;
				}
			}
			flushUncarried();
			if (!ok)
			{
				m_graphKey = 0;
				// The first refusal is the reason (the status lists every product's own).
				std::string first;
				for (const auto& kv : m_products)
					if (!kv.second.refusal.empty()) { first = kv.second.refusal; break; }
				if (first.empty() && !m_warmupError.empty())
					first = "shader warm-up failed: " + m_warmupError;
				m_error = "an analysis product is unavailable (see the status)" + (first.empty() ? std::string() : ": " + first);
			}
			else
			{
				m_graphKey = key;
				m_settingsGen = settingsGen;
				if (m_counters.failures == 0 && m_counters.warmupFailures == 0)
					m_error.clear();
			}
			return ok;
		}

		uint64_t SkeletonGpuDispatcher::ComputeWarmUpKey(Dims dims) const
		{
			bool anyTap = false;
			uint64_t key = 0xCBF29CE484222325ull;
			for (const auto& kv : m_products)
			{
				if (!kv.second.tex)
					continue;
				const VpLaneProducts::IProductKernel* k = KernelOf(kv.first);
				if (!k)
					continue;
				key = Mix(key, kv.first);
				if (k->NeedsTap())
					anyTap = true;
				if (kv.first == VpSkeleton::kP10GrainSplit)
				{
					// GrainSplitGpu specializes GS_W/GS_H/GS_B/GS_COMPACT in GLSL #defines.
					key = Mix(Mix(Mix(key, dims.width), dims.height), kv.second.tex->TermCount());
				}
				else if (kv.first == VpSkeleton::kP11RegionBlockStats)
				{
					key = Mix(Mix(key, k->OptionalOutputWanted() ? 1u : 0u), k->SummaryWanted() ? 1u : 0u);
				}
			}
			key = Mix(key, anyTap ? 1u : 0u);
			key = Mix(key, (anyTap && static_cast<bool>(m_p13Lookup)) ? 1u : 0u);
			return key;
		}

		bool SkeletonGpuDispatcher::WarmUpConfiguredShaders(Dims dims, uint64_t warmKey)
		{
			if (!Valid() || dims.width == 0 || dims.height == 0)
				return true;

			bool anyActive = false;
			bool anyTap = false;
			bool p10Active = false;
			bool p10Compact = false;
			pl_fmt p10CompactFmtA = nullptr;
			pl_fmt p10CompactFmtB = nullptr;
			bool p11Active = false;
			bool p11P16 = false;
			bool p12Active = false;
			for (const auto& kv : m_products)
			{
				if (!kv.second.tex)
					continue;
				const VpLaneProducts::IProductKernel* k = KernelOf(kv.first);
				if (!k)
					continue;
				anyActive = true;
				if (k->NeedsTap())
					anyTap = true;
				if (kv.first == VpSkeleton::kP10GrainSplit)
				{
					p10Active = true;
					p10Compact = kv.second.tex->TermCount() >= 3u;
					if (p10Compact)
					{
						const pl_tex tA = kv.second.tex->LiveBuffers() > 0 ? kv.second.tex->Live(0, 0) : kv.second.tex->Ring(0, 0);
						const pl_tex tB = kv.second.tex->LiveBuffers() > 0 ? kv.second.tex->Live(0, 1) : kv.second.tex->Ring(0, 1);
						p10CompactFmtA = tA ? tA->params.format : nullptr;
						p10CompactFmtB = tB ? tB->params.format : nullptr;
					}
				}
				else if (kv.first == VpSkeleton::kP11RegionBlockStats)
				{
					p11Active = true;
					p11P16 = k->OptionalOutputWanted();
				}
				else if (kv.first == VpSkeleton::kP12LightLevel)
				{
					p12Active = true;
				}
			}
			if (!anyActive)
			{
				m_warmedGpu = m_gpu;
				m_warmedKey = warmKey;
				m_warmupError.clear();
				return true;
			}

			WatchAttributionIfEnabled();
			++m_counters.warmupRuns;
			m_warmupError.clear();

			struct ScratchGuard
			{
				pl_gpu gpu = nullptr;
				VpLaneProducts::WarmUpScratch s;
				pl_tex p13RawRgba8 = nullptr;

				explicit ScratchGuard(pl_gpu g) : gpu(g) {}
				~ScratchGuard()
				{
					if (!gpu)
						return;
					if (p13RawRgba8)
						pl_tex_destroy(gpu, &p13RawRgba8);
					if (s.rg16)
						pl_tex_destroy(gpu, &s.rg16);
					if (s.rg16f)
						pl_tex_destroy(gpu, &s.rg16f);
					for (pl_tex& t : s.rgba32f)
						if (t)
							pl_tex_destroy(gpu, &t);
					for (pl_tex& t : s.rg32f)
						if (t)
							pl_tex_destroy(gpu, &t);
					if (s.tapB)
						pl_tex_destroy(gpu, &s.tapB);
					if (s.tapA)
						pl_tex_destroy(gpu, &s.tapA);
				}
			} guard(m_gpu);

			auto noteErr = [&](const std::string& msg) {
				if (msg.empty())
					return;
				if (!m_warmupError.empty())
					m_warmupError += "; ";
				m_warmupError += msg;
			};

			bool warmOk = true;
			constexpr int kTapEdge = VpLaneProducts::WarmUpScratch::kTapEdge;
			constexpr int kGridEdge = VpLaneProducts::WarmUpScratch::kGridEdge;

			if (anyTap)
			{
				const pl_fmt fR16 = VpSkeleton::PlTexBackend::FindFormat(m_gpu, VpSkeleton::TexFormat::R16);
				const uint16_t tapZeros[kTapEdge * kTapEdge] = {};
				guard.s.tapA = CreateWarmUpScratchTex(m_gpu, fR16, kTapEdge, kTapEdge, true, tapZeros);
				guard.s.tapB = CreateWarmUpScratchTex(m_gpu, fR16, kTapEdge, kTapEdge, true, tapZeros);
				if (!guard.s.tapA || !guard.s.tapB)
				{
					noteErr("failed to create R16 scratch tap textures");
					warmOk = false;
				}
				if (static_cast<bool>(m_p13Lookup))
				{
					const pl_fmt fRgba8 = VpvGpu::RawRgba8Format(m_gpu);
					const uint32_t rawZeros[kTapEdge * kTapEdge] = {};
					guard.p13RawRgba8 = CreateWarmUpScratchTex(m_gpu, fRgba8, kTapEdge, kTapEdge, false, rawZeros);
					if (!guard.p13RawRgba8)
					{
						noteErr("failed to create RGBA8 scratch texture for P13 DV tap warm-up");
						warmOk = false;
					}
				}
			}

			size_t needRgba32f = 0;
			if (p12Active)
				needRgba32f = (std::max)(needRgba32f, size_t(1));
			if (p10Active)
				needRgba32f = (std::max)(needRgba32f, p10Compact ? size_t(4) : size_t(5));
			if (p11Active)
				needRgba32f = (std::max)(needRgba32f, p11P16 ? size_t(8) : size_t(6));
			if (needRgba32f > 0)
			{
				const pl_fmt f4 = VpSkeleton::PlTexBackend::FindFormat(m_gpu, VpSkeleton::TexFormat::RGBA32F);
				const float f4Zeros[4] = {};
				for (size_t i = 0; i < needRgba32f; ++i)
				{
					guard.s.rgba32f[i] = CreateWarmUpScratchTex(m_gpu, f4, kGridEdge, kGridEdge, true, f4Zeros);
					if (!guard.s.rgba32f[i])
					{
						noteErr("failed to create RGBA32F scratch output texture");
						warmOk = false;
						break;
					}
				}
			}

			if (p10Active)
			{
				const pl_fmt f2 = VpSkeleton::PlTexBackend::FindFormat(m_gpu, VpSkeleton::TexFormat::RG32F);
				const float f2Zeros[2] = {};
				for (size_t i = 0; i < 2; ++i)
				{
					guard.s.rg32f[i] = CreateWarmUpScratchTex(m_gpu, f2, kGridEdge, kGridEdge, true, f2Zeros);
					if (!guard.s.rg32f[i])
					{
						noteErr("failed to create RG32F scratch texture for P10 warm-up");
						warmOk = false;
						break;
					}
				}
				if (p10Compact)
				{
					const uint16_t u2Zeros[2] = {};
					guard.s.rg16f = CreateWarmUpScratchTex(m_gpu, p10CompactFmtA, kGridEdge, kGridEdge, true, u2Zeros);
					guard.s.rg16 = CreateWarmUpScratchTex(m_gpu, p10CompactFmtB, kGridEdge, kGridEdge, true, u2Zeros);
					if (!guard.s.rg16f || !guard.s.rg16)
					{
						noteErr("failed to create compact split scratch textures for P10 warm-up");
						warmOk = false;
					}
				}
			}

			if (anyTap && guard.s.tapA && guard.s.tapB)
			{
				RegionEvidence::Rect fullScratch;
				fullScratch.left = 0;
				fullScratch.top = 0;
				fullScratch.right = kTapEdge;
				fullScratch.bottom = kTapEdge;
				if (!VpLaneProducts::ExtendTap(m_dispatch, guard.s.tapA, guard.s.tapB, fullScratch, nullptr))
				{
					noteErr("ExtendTap warm-up dispatch failed");
					warmOk = false;
				}
				if (static_cast<bool>(m_p13Lookup))
				{
					if (!VpLaneProducts::BuildTapFromP13Luma(m_dispatch, guard.s.tapA, guard.s.tapB, 0u, nullptr))
					{
						noteErr("BuildTapFromP13Luma warm-up dispatch failed");
						warmOk = false;
					}
					if (guard.p13RawRgba8 &&
						!VpLaneProducts::BuildDvTapFromP13Raw(m_dispatch, guard.p13RawRgba8, guard.s.tapB, false, 0u, nullptr))
					{
						noteErr("BuildDvTapFromP13Raw warm-up dispatch failed");
						warmOk = false;
					}
				}
			}

			for (const auto& kv : m_products)
			{
				if (!kv.second.tex)
					continue;
				VpLaneProducts::IProductKernel* k = KernelOf(kv.first);
				if (!k)
					continue;
				std::string kErr;
				if (!k->WarmUp(m_gpu, m_dispatch, dims, guard.s, kErr))
				{
					noteErr(kErr.empty() ? "kernel warm-up failed" : kErr);
					warmOk = false;
				}
			}

			if (warmOk)
			{
				m_warmedGpu = m_gpu;
				m_warmedKey = warmKey;
			}
			else
			{
				++m_counters.warmupFailures;
				if (m_error.empty())
					m_error = "shader warm-up failed: " + m_warmupError;
			}
			return warmOk;
		}

		pl_tex SkeletonGpuDispatcher::StaticStore::Rgba32f(const void* owner, int slot, int w, int h, const float* rgba, bool replace)
		{
			m_error.clear();
			const pl_gpu gpu = m_gpu != nullptr ? *m_gpu : nullptr;
			if (!gpu)
			{
				m_error = "no GPU device";
				return nullptr;
			}
			const auto key = std::make_pair(owner, slot);
			const auto it = m_tex.find(key);
			if (it != m_tex.end())
			{
				if (!replace)
					return it->second;
				pl_tex_destroy(gpu, &it->second);
				m_tex.erase(it);
			}
			const pl_fmt fmt = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
			if (!fmt)
			{
				m_error = "the device has no sampleable and storable rgba32f texture format";
				return nullptr;
			}
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.sampleable = true;
			tp.initial_data = rgba;
			pl_tex tex = pl_tex_create(gpu, &tp);
			if (!tex)
			{
				m_error = std::string("the GPU refused a ") + std::to_string(w) + "x" + std::to_string(h) + " rgba32f texture";
				return nullptr;
			}
			m_tex[key] = tex;
			return tex;
		}

		void SkeletonGpuDispatcher::StaticStore::Forget(const void* owner)
		{
			const pl_gpu gpu = m_gpu != nullptr ? *m_gpu : nullptr;
			for (auto it = m_tex.begin(); it != m_tex.end();)
			{
				if (it->first.first == owner)
				{
					if (gpu)
						pl_tex_destroy(gpu, &it->second);
					it = m_tex.erase(it);
				}
				else
					++it;
			}
		}

		void SkeletonGpuDispatcher::StaticStore::Clear()
		{
			const pl_gpu gpu = m_gpu != nullptr ? *m_gpu : nullptr;
			for (auto& kv : m_tex)
				if (gpu && kv.second)
					pl_tex_destroy(gpu, &kv.second);
			m_tex.clear();
		}

		void SkeletonGpuDispatcher::StaticStore::Abandon()
		{
			m_tex.clear();
		}

		void SkeletonGpuDispatcher::FlushReleases()
		{
			NotePeakBytes();
			// W23-SK-B1: keep any graveyard entry still pinned by an external Acquire keepAlive until released.
			std::vector<std::shared_ptr<GpuProductTextures>> stillPinned;
			for (auto& tex : m_graveyard)
			{
				if (tex && tex.use_count() > 1)
					stillPinned.push_back(std::move(tex));
				else if (tex)
				{
					tex.reset();
					++m_counters.releasesDone;
				}
			}
			m_graveyard.swap(stillPinned);
			DrainRetiredTextures();
		}

		void SkeletonGpuDispatcher::Release()
		{
			NotePeakBytes();
			FlushReleases();
			for (auto& kv : m_products)
			{
				if (kv.second.tex)
				{
					if (kv.second.tex.use_count() == 1)
						++m_counters.releasesDone;
					else
						m_graveyard.push_back(kv.second.tex);
					kv.second.tex.reset();
				}
				if (kv.second.timer && m_gpu)
					pl_timer_destroy(m_gpu, &kv.second.timer);
			}
			m_products.clear();
			DrainRetiredTextures();
			for (Tap& t : m_taps)
			{
				if (t.tap && m_gpu)
					pl_tex_destroy(m_gpu, &t.tap);
				if (t.extended && m_gpu)
					pl_tex_destroy(m_gpu, &t.extended);
				t = Tap{};
			}
			for (const auto& k : m_kernels)
				if (m_gpu)
					k->Release(m_gpu);
			m_statics.Clear();   // the kernels' stand-ins and LUT (their Release asked for it; this catches the rest)
			m_graphKey = 0;
			m_dims = Dims{ 0, 0 };
			m_warmedGpu = nullptr;
			m_warmedKey = 0;
			m_warmupError.clear();
			m_tapRingClampNote.clear();
		}

		const GpuProductTextures* SkeletonGpuDispatcher::TexturesOf(ProductId id) const
		{
			const auto it = m_products.find(id);
			return it == m_products.end() ? nullptr : it->second.tex.get();
		}

		std::shared_ptr<const GpuProductTextures> SkeletonGpuDispatcher::SharedTexturesOf(ProductId id) const
		{
			const auto it = m_products.find(id);
			return it == m_products.end() ? std::shared_ptr<const GpuProductTextures>() : std::shared_ptr<const GpuProductTextures>(it->second.tex);
		}

		bool SkeletonGpuDispatcher::Available(ProductId id) const
		{
			const auto it = m_products.find(id);
			return it != m_products.end() && it->second.tex != nullptr;
		}

		bool SkeletonGpuDispatcher::HoldsVideoMemory() const
		{
			if (AllocatedBytes() != 0 || GraveyardBytes() != 0)
				return true;
			for (const Tap& t : m_taps)
				if (t.tap != nullptr || t.extended != nullptr)
					return true;
			return false;
		}

		void SkeletonGpuDispatcher::Abandon()
		{
			// The renderer's device is gone: nothing may be handed to libplacebo any more (its objects died with it).
			m_gpu = nullptr;
			if (m_texPool)
			{
				std::lock_guard<std::mutex> lk(m_texPool->mutex);
				m_texPool->backend.gpu = nullptr;
				m_texPool->abandoned = true;
				m_texPool->retired.clear();
			}
			m_dispatch = nullptr;
			m_attributionWatched = false;
			m_lane = nullptr;
			for (std::unique_ptr<VpLaneProducts::IProductKernel>& k : m_kernels)
				if (k)
					k->Abandon();
			m_statics.Abandon();
			for (Tap& t : m_taps)
			{
				t = Tap{};
			}
			for (auto& kv : m_products)
				kv.second.timer = nullptr;
			// W23-SK-M4: clear dead-device product maps and graveyard immediately (with backend.gpu == nullptr).
			m_graveyard.clear();
			m_products.clear();
			m_graphKey = 0;
			m_dims = Dims{ 0, 0 };
			m_warmedGpu = nullptr;
			m_warmedKey = 0;
			m_warmupError.clear();
			m_tapRingClampNote.clear();
		}

		uint64_t SkeletonGpuDispatcher::AllocatedBytes() const
		{
			uint64_t b = 0;
			for (const auto& kv : m_products)
				if (kv.second.tex)
					b += kv.second.tex->Bytes();
			return b;
		}

		uint64_t SkeletonGpuDispatcher::GraveyardBytes() const
		{
			uint64_t b = 0;
			for (const std::shared_ptr<GpuProductTextures>& tex : m_graveyard)
				if (tex)
					b += tex->Bytes();
			if (m_texPool)
			{
				std::lock_guard<std::mutex> lk(m_texPool->mutex);
				for (const std::unique_ptr<GpuProductTextures>& tex : m_texPool->retired)
					if (tex)
						b += tex->Bytes();
			}
			return b;
		}

		void SkeletonGpuDispatcher::NotePeakBytes()
		{
			const uint64_t cur = AllocatedBytes() + GraveyardBytes();
			if (cur > m_peakBytes)
				m_peakBytes = cur;
		}

		pl_tex SkeletonGpuDispatcher::TapOf(uint64_t seq, bool extended) const
		{
			for (const Tap& t : m_taps)
				if (t.used && t.seq == seq)
					return extended ? (t.extendedDone ? t.extended : nullptr) : t.tap;
			return nullptr;
		}

		SkeletonGpuDispatcher::Tap* SkeletonGpuDispatcher::TapFor(uint64_t seq, bool create)
		{
			for (Tap& t : m_taps)
				if (t.used && t.seq == seq)
					return &t;
			if (!create || m_taps.empty())
			{
				m_tapError = "the tap plane of frame " + std::to_string(seq) + " is not there (evicted, or its first chunk did not run)";
				return nullptr;
			}
			// W23-SK-H2 / W23-REG-M1: release stale pins whose frame has already left the lane source ring, then
			// prefer an unused slot, then the lowest-seq unpinned slot; only evict a pinned slot if all are pinned.
			if (m_lane != nullptr)
			{
				VpSkeleton::SourceFrameView probe;
				for (Tap& t : m_taps)
					if (t.used && t.pinned && t.seq != seq && !m_lane->SourceOf(t.seq, &probe))
						t.pinned = false;
			}
			Tap* victim = nullptr;
			m_tapError.clear();
			for (Tap& t : m_taps)
			{
				if (!t.used)
				{
					victim = &t;
					break;
				}
				if (!t.pinned && (victim == nullptr || t.seq < victim->seq))
					victim = &t;
			}
			if (victim == nullptr)
			{
				victim = &m_taps[0];
				for (Tap& t : m_taps)
					if (t.seq < victim->seq)
						victim = &t;
			}
			const int w = int(m_dims.width), h = int(m_dims.height);
			const bool readable = m_texPool && m_texPool->backend.hostReadable;
			std::string why;
			if (!CreateR16(m_gpu, victim->tap, w, h, readable, why) || !CreateR16(m_gpu, victim->extended, w, h, readable, why))
			{
				victim->used = false;
				victim->pinned = false;
				victim->seq = 0;
				victim->bands = 0;
				victim->tapLuma = nullptr;
				victim->tapShift = 0;
				victim->p13Built = false;
				victim->p13Tex = nullptr;
				victim->p13Shift = 0;
				victim->sourceBits = 0;
				victim->extendedDone = false;
				victim->picture = RegionEvidence::Rect{};
				m_tapError = why;
				return nullptr;
			}
			victim->used = true;
			victim->pinned = false;
			victim->seq = seq;
			victim->bands = 0;
			victim->tapLuma = nullptr;
			victim->tapShift = 0;
			victim->p13Built = false;
			victim->p13Tex = nullptr;
			victim->p13Shift = 0;
			victim->sourceBits = 0;
			victim->extendedDone = false;
			victim->picture = RegionEvidence::Rect{};
			return victim;
		}

		bool SkeletonGpuDispatcher::TryBuildTapFromP13(Tap& t, uint64_t seq, pl_timer timer)
		{
			if (!m_p13Lookup)
				return false;
			P13TapSource p13;
			if (!m_p13Lookup(seq, &p13) || !p13.tex)
				return false;
			if (!p13.dvRaw && (p13.sourceBits < 8u || p13.sourceBits > 12u || p13.msbShift + p13.sourceBits > 16u))
				return false;
			if (uint32_t(p13.tex->params.w) != m_dims.width || uint32_t(p13.tex->params.h) != m_dims.height)
				return false;
			const uint32_t bands = VpLaneProducts::TapBands(m_dims);
			const uint32_t shift = p13.dvRaw ? p13.dvBitShift : p13.msbShift;
			const int resolvedBits = p13.dvRaw ? 12 : static_cast<int>(p13.sourceBits);
			if (t.p13Built && t.bands == bands && t.p13Tex == p13.tex && t.p13Shift == shift)
			{
				t.sourceBits = resolvedBits;
				return true;
			}
			const bool ok = p13.dvRaw
				? VpLaneProducts::BuildDvTapFromP13Raw(m_dispatch, p13.tex, t.tap, p13.dvBigEndian, p13.dvBitShift, timer)
				: VpLaneProducts::BuildTapFromP13Luma(m_dispatch, p13.tex, t.tap, p13.msbShift, timer);
			if (!ok)
				return false;
			t.p13Built = true;
			t.p13Tex = p13.tex;
			t.p13Shift = shift;
			t.sourceBits = resolvedBits;
			t.tapLuma = nullptr;
			t.tapShift = 0;
			t.bands = bands;
			t.extendedDone = false;
			++m_counters.p13TapHits;
			return true;
		}

		bool SkeletonGpuDispatcher::EnsureTap(Tap& t, const VpSkeleton::SourceFrameView* view, const RegionEvidence::Rect& picture,
			const char* missingSourceWhy, pl_timer timer)
		{
			const Dims d = m_dims;
			const uint32_t bands = VpLaneProducts::TapBands(d);
			const bool haveCompleteCpuTap = !t.p13Built && t.bands == bands && t.tapLuma != nullptr
				&& (view == nullptr || !view->Valid() || (t.tapLuma == view->luma && t.tapShift == view->msbShift));
			const bool haveGpuTap = !haveCompleteCpuTap
				&& (TryBuildTapFromP13(t, t.seq, timer) || (t.p13Built && t.bands == bands));
			if (!haveGpuTap && !haveCompleteCpuTap)
			{
				if (view == nullptr || !view->Valid())
					return Fail(missingSourceWhy ? missingSourceWhy : "the tap plane has no source frame");
				const int viewBits = (view->sourceBits >= 8 && view->sourceBits <= 12)
					? static_cast<int>(view->sourceBits)
					: (view->msbShift == 4 ? 12 : 0);
				if (t.p13Built || t.tapLuma != view->luma || t.tapShift != view->msbShift)
				{
					t.p13Built = false;
					t.p13Tex = nullptr;
					t.p13Shift = 0;
					t.bands = 0;
					t.extendedDone = false;
					t.tapLuma = view->luma;
					t.tapShift = view->msbShift;
					t.sourceBits = viewBits;
				}
				else if (viewBits > 0)
				{
					t.sourceBits = viewBits;
				}
				const uint32_t rpb = VpLaneProducts::TapRowsPerBand(d);
				bool didCpuUpload = false;
				while (t.bands < bands)
				{
					const uint32_t y0 = t.bands * rpb;
					const uint32_t y1 = (std::min)(d.height, y0 + rpb);
					if (!VpLaneProducts::UploadTapRows(m_gpu, t.tap, *view, y0, y1, m_scratch))
						return Fail("the tap plane could not be uploaded");
					++t.bands;
					++m_counters.tapBands;
					didCpuUpload = true;
				}
				if (didCpuUpload)
					++m_counters.cpuTapFallbacks;
			}
			const bool pictureChanged = t.picture.left != picture.left || t.picture.top != picture.top ||
				t.picture.right != picture.right || t.picture.bottom != picture.bottom;
			if (!t.extendedDone || pictureChanged)
			{
				t.extendedDone = false;
				// W23-SK-M3: time the extend pass with the owning product's timer, and record ComputeOnce (W23-SK-H2).
				if (!VpLaneProducts::ExtendTap(m_dispatch, t.tap, t.extended, picture, timer))
					return Fail("the extend pass failed");
				t.picture = picture;
				const bool fullFrame = picture.left == 0 && picture.top == 0
					&& picture.right == int(d.width) && picture.bottom == int(d.height);
				const uint64_t extendVariant = fullFrame ? 0ull
					: ((uint64_t(uint16_t(picture.left)) << 48)
					 | (uint64_t(uint16_t(picture.top)) << 32)
					 | (uint64_t(uint16_t(picture.right)) << 16)
					 | uint64_t(uint16_t(picture.bottom)));
				VPV_COMPUTE_ONCE_AT("lane_tap_extend", t.seq, extendVariant);
				t.extendedDone = true;
				++m_counters.extends;
			}
			return true;
		}

		void SkeletonGpuDispatcher::PollTimer(ProductState& ps)
		{
			if (!ps.timer)
				return;
			for (uint64_t ns; (ns = pl_timer_query(m_gpu, ps.timer)) != 0;)
			{
				ps.lastNs = ns;
				ps.cost.NoteResult(ns);
			}
			ps.cost.NotePoll();
		}

		bool SkeletonGpuDispatcher::BuildContext(KernelContext& c, const Node& node, uint64_t seq, bool live,
			const VpSkeleton::LaneJobContext* job, uint32_t missing)
		{
			c.gpu = m_gpu;
			c.dispatch = m_dispatch;
			c.id = node.id;
			c.seq = seq;
			c.epoch = m_epochOf ? m_epochOf() : 0u;
			c.dims = m_dims;
			c.live = live;
			c.missing = missing;
			const auto it = m_products.find(node.id);
			if (it == m_products.end() || !it->second.tex)
				return false;
			c.own = it->second.tex.get();
			c.timer = it->second.timer;
			c.inCount = node.inputCount;
			for (size_t k = 0; k < node.inputCount && k < c.in.size(); ++k)
			{
				VpLaneProducts::GpuInput& in = c.in[k];
				in = VpLaneProducts::GpuInput();
				in.id = node.inputs[k].product;
				uint64_t s = 0u;
				const bool haveInputSeq = VpSkeleton::InputSeq(node.inputs[k], seq, &s);
				const auto pt = m_products.find(in.id);
				in.tex = pt == m_products.end() ? nullptr : pt->second.tex.get();
				if (job != nullptr)
				{
					// Lane: the pins the runner made (ring slot or live buffer of the input frame).
					if (job->inputs != nullptr && k < job->inputs->count && job->inputs->sets[k] != nullptr)
					{
						// Fail closed if a carried GPU input was invalidated by InvalidateCarriedGpu so
						// downstream gap jobs never read uninitialized VRAM from a failed carry blit.
						if (m_lane != nullptr && m_lane->ReadOf(in.id, job->inputs->seqs[k]).state == VpSkeleton::AnalysisLane::ProductRead::Failed)
						{
							c.error = "a carried GPU input was invalidated";
							return false;
						}
						in.live = job->inputs->liveIndex[k];
						in.ringSlot = in.live >= 0 ? -1 : int(job->inputs->sets[k]->SlotOf(job->inputs->seqs[k]));
						in.cpu = job->inputData[k];
						in.cpuBytes = in.cpu != nullptr && in.id == VpSkeleton::kP4SourceStats ? size_t(VpLaneProducts::kStatsBytes) : 0u;
						in.missing = (missing >> k) & 1u;
					}
				}
				else if (!haveInputSeq)
				{
					in.missing = 1u;
				}
				else if (m_lane != nullptr && ((missing >> k) & 1u) == 0)
				{
					const VpSkeleton::AnalysisLane::PinnedProductRead pr = m_lane->ReadAndPinOf(in.id, s);
					const VpSkeleton::AnalysisLane::ProductRead& r = pr.read;
					c.inputPins[k] = pr.pin;
					if (r.state == VpSkeleton::AnalysisLane::ProductRead::Ring)
						in.ringSlot = r.info.index;
					else if (r.state == VpSkeleton::AnalysisLane::ProductRead::Live)
						in.live = r.info.index;
					in.cpu = r.cpu;
					in.cpuBytes = r.cpuBytes;
					in.missing = in.ringSlot < 0 && in.live < 0 && in.cpu == nullptr;
				}
				if (in.missing)
					c.missing |= 1u << k;
			}
			// History products (P12): the product's own frame seq - 1.
			if (it->second.history > 0 && seq > 0 && m_lane != nullptr)
			{
				const VpSkeleton::AnalysisLane::ProductRead r = m_lane->ReadOf(node.id, seq - 1);
				if (r.state == VpSkeleton::AnalysisLane::ProductRead::Ring)
					c.ownPrevRingSlot = r.info.index;
				else if (r.state == VpSkeleton::AnalysisLane::ProductRead::Live)
					c.ownPrevLive = r.info.index;
			}
			return true;
		}

		bool SkeletonGpuDispatcher::Dispatch(const VpSkeleton::LaneJobContext& job, uint32_t chunk, uint32_t chunkCount)
		{
			if (!Valid() || job.node == nullptr)
				return Fail("no GPU device");
			WatchAttributionIfEnabled();
			const Node& node = *job.node;
			VpLaneProducts::IProductKernel* k = KernelOf(node.id);
			if (!k)
				return Fail("no kernel for the product");
			// F182: guard against stale deferred GPU takeover after a reset / epoch advance (0 = unset sentinel).
			if (job.header != nullptr && job.seq != 0 && job.header->seq != 0 && job.header->seq != job.seq)
				return Fail("stale takeover stamp");
			KernelContext c;
			if (!BuildContext(c, node, job.seq, false, &job, 0u))
				return Fail(c.error.empty() ? "the product has no textures" : c.error);
			for (size_t t = 0; t < c.out.size(); ++t)
				c.out[t] = c.own->Ring(size_t(job.ringSlot), t);
			while (c.outCount < c.out.size() && c.out[c.outCount])
				++c.outCount;
			if (c.outCount == 0)
				return Fail("the lane slot has no textures");
			++m_counters.laneChunks;
			ProductState& ps = m_products[node.id];
			PollTimer(ps);
			// FIX-S0-COST: the header's cost is the frame's pass SUM (the mean ms per frame over all timed passes), not the last single pass.
			if (job.header != nullptr && ps.cost.timedFrames != 0)
				job.header->costUs = uint32_t((std::min<double>)(ps.cost.MeanFrameMs() * 1000.0, 4294967295.0));

			const bool ownsTap = node.id == VpSkeleton::kP10GrainSplit;
			const uint32_t bands = ownsTap ? VpLaneProducts::TapBands(m_dims) : 0u;
			const uint32_t prefix = ownsTap ? bands + 1u : 0u;
			if (chunkCount != prefix + k->Steps(m_dims))
				return Fail("the lane plan does not match the product's passes");
			const VpLaneProducts::GpuInput* p4 = c.Input(VpSkeleton::kP4SourceStats);
			const RegionEvidence::Rect picture = ResolveActivePictureRect(
				m_host, job.seq, p4, int(m_dims.width), int(m_dims.height));
			if (ownsTap && chunk < prefix)
			{
				Tap* t = TapFor(job.seq, chunk == 0);
				if (!t)
					return Fail("the tap plane is missing: " + m_tapError);
				if (chunk == 0)
				{
					// A new job for this seq (a graph swap hands an unfinished job to the next runner, possibly for the same
					// frame): the tap's upload progress restarts with it, and stays pinned until P10 finishes.
					t->bands = 0;
					t->tapLuma = nullptr;
					t->tapShift = 0;
					t->p13Built = false;
					t->p13Tex = nullptr;
					t->p13Shift = 0;
					t->sourceBits = 0;
					t->extendedDone = false;
					t->picture = RegionEvidence::Rect{};
					t->pinned = true;
					// G1: build the R16 tap directly on GPU from P13 when present (zero CPU UploadTapRows).
					if (TryBuildTapFromP13(*t, job.seq, ps.timer))
						return true;
				}
				if (chunk < bands)
				{
					if (t->p13Built && t->bands == bands)
						return true;
					if (job.source == nullptr || !job.source->Valid())
					{
						t->pinned = false;
						return Fail("the lane job has no source frame");
					}
					if (chunk == 0)
					{
						t->tapLuma = job.source->luma;
						t->tapShift = job.source->msbShift;
						t->sourceBits = (job.source->sourceBits >= 8 && job.source->sourceBits <= 12)
							? static_cast<int>(job.source->sourceBits)
							: (job.source->msbShift == 4 ? 12 : 0);
					}
					if (t->bands != chunk)
					{
						t->pinned = false;
						return Fail("the tap bands are out of order");
					}
					const uint32_t rpb = VpLaneProducts::TapRowsPerBand(m_dims);
					const uint32_t y0 = chunk * rpb;
					if (!VpLaneProducts::UploadTapRows(m_gpu, t->tap, *job.source, y0, (std::min)(m_dims.height, y0 + rpb), m_scratch))
					{
						t->pinned = false;
						return Fail("the tap plane could not be uploaded");
					}
					++t->bands;
					++m_counters.tapBands;
					if (chunk == 0)
						++m_counters.cpuTapFallbacks;
					return true;
				}
				t->extendedDone = false;
				const VpSkeleton::SourceFrameView* srcView = (job.source && job.source->Valid()) ? job.source : nullptr;
				if (!EnsureTap(*t, srcView, picture, "the lane job has no source frame", ps.timer))
				{
					t->pinned = false;
					return false;
				}
				return true;
			}
			Tap* usedTap = nullptr;
			if (k->NeedsTap())
			{
				Tap* t = TapFor(job.seq, !ownsTap);
				if (!t)
					return Fail("the tap plane is missing: " + m_tapError);
				if (!ownsTap)
				{
					const VpSkeleton::SourceFrameView* srcView = (job.source && job.source->Valid()) ? job.source : nullptr;
					if (!EnsureTap(*t, srcView, picture, "the lane job has no source frame", ps.timer))
						return false;
				}
				usedTap = t;
				c.tap = t->tap;
				c.extended = t->extendedDone ? t->extended : nullptr;
				c.picture = t->picture;
				c.sourceBits = t->sourceBits;
			}
			else
				c.picture = picture;
			if (!k->Step(c, chunk - prefix))
			{
				if (ownsTap && usedTap)
					usedTap->pinned = false;
				return Fail(c.error.empty() ? k->LastError() : c.error);
			}
			if (chunk + 1u == chunkCount)
			{
				if (ownsTap && usedTap)
					usedTap->pinned = false;
				ps.cost.NoteFrameDone();
			}
			return true;
		}

		bool SkeletonGpuDispatcher::DispatchLive(const Node& node, uint64_t seq, int liveIndex, const VpSkeleton::Header&,
			uint32_t missingInputs)
		{
			if (!Valid())
				return Fail("no GPU device");
			WatchAttributionIfEnabled();
			VpLaneProducts::IProductKernel* k = KernelOf(node.id);
			if (!k)
				return Fail("no kernel for the product");
			KernelContext c;
			if (!BuildContext(c, node, seq, true, nullptr, missingInputs))
				return Fail(c.error.empty() ? "the product has no textures" : c.error);
			for (size_t t = 0; t < c.out.size(); ++t)
				c.out[t] = c.own->Live(size_t(liveIndex), t);
			while (c.outCount < c.out.size() && c.out[c.outCount])
				++c.outCount;
			if (c.outCount == 0)
				return Fail("the live buffer has no textures");
			ProductState& ps = m_products[node.id];
			PollTimer(ps);
			const VpLaneProducts::GpuInput* p4 = c.Input(VpSkeleton::kP4SourceStats);
			c.picture = ResolveActivePictureRect(m_host, seq, p4, int(m_dims.width), int(m_dims.height));
			Tap* usedTap = nullptr;
			if (k->NeedsTap())
			{
				VpSkeleton::SourceFrameView view;
				const bool have = m_lane != nullptr ? m_lane->SourceOf(seq, &view) : (m_liveSource && m_liveSource(seq, &view));
				Tap* t = TapFor(seq, true);
				if (!t)
					return Fail("the tap plane could not be made: " + m_tapError);
				if (!EnsureTap(*t, have ? &view : nullptr, c.picture, "the live fill has no source frame", ps.timer))
				{
					if (node.id == VpSkeleton::kP10GrainSplit)
						t->pinned = false;
					return Fail(m_error.empty() ? "the tap plane could not be made" : m_error);
				}
				usedTap = t;
				c.tap = t->tap;
				c.extended = t->extended;
				c.picture = t->picture;
				c.sourceBits = t->sourceBits;
			}
			const uint32_t steps = k->Steps(m_dims);
			for (uint32_t i = 0; i < steps; ++i)
				if (!k->Step(c, i))
				{
					if (usedTap && node.id == VpSkeleton::kP10GrainSplit)
						usedTap->pinned = false;
					return Fail(c.error.empty() ? k->LastError() : c.error);
				}
			if (usedTap && node.id == VpSkeleton::kP10GrainSplit)
				usedTap->pinned = false;
			++m_counters.liveFills;
			ps.cost.NoteFrameDone();
			return true;
		}

		bool SkeletonGpuDispatcher::BlitRingToLive(VpSkeleton::ProductId id, int ringSlot, int liveIndex)
		{
			if (!Valid() || ringSlot < 0 || liveIndex < 0)
				return Fail("invalid GPU ring-to-live blit arguments");
			const auto it = m_products.find(id);
			if (it == m_products.end() || !it->second.tex)
				return Fail("the product has no textures for ring-to-live blit");
			const VpLaneProducts::GpuProductTextures& tex = *it->second.tex;
			const size_t terms = tex.TermCount();
			if (terms == 0u || size_t(ringSlot) >= tex.RingBuffers() || size_t(liveIndex) >= tex.LiveBuffers())
				return Fail("ring-to-live slot index out of range");
			VpLaneProducts::IProductKernel* k = KernelOf(id);
			for (size_t t = 0; t < terms; ++t)
			{
				const pl_tex src = tex.Ring(size_t(ringSlot), t);
				const pl_tex dst = tex.Live(size_t(liveIndex), t);
				if (!src || !dst || !src->params.blit_src || !dst->params.blit_dst ||
					src->params.w != dst->params.w || src->params.h != dst->params.h ||
					src->params.format != dst->params.format)
				{
					return Fail("ring-to-live slot could not be blitted (non-blittable or incompatible texture)");
				}
			}
			for (size_t t = 0; t < terms; ++t)
			{
				const pl_tex src = tex.Ring(size_t(ringSlot), t);
				const pl_tex dst = tex.Live(size_t(liveIndex), t);
				pl_tex_blit_params bp{};
				bp.src = src;
				bp.dst = dst;
				bp.src_rc = { 0, 0, 0, src->params.w, src->params.h, 1 };
				bp.dst_rc = { 0, 0, 0, dst->params.w, dst->params.h, 1 };
				bp.sample_mode = PL_TEX_SAMPLE_NEAREST;
				pl_tex_blit(m_gpu, &bp);
				if (k)
					k->OnSlotBlitted(t, src, dst);
			}
			++m_counters.liveFills;
			return true;
		}

		void SkeletonGpuDispatcher::OnJobCancelled(VpSkeleton::ProductId id, uint64_t seq)
		{
			if (id != VpSkeleton::kP10GrainSplit)
				return;
			for (Tap& t : m_taps)
			{
				if (t.used && t.seq == seq)
					t.pinned = false;
			}
		}

		GpuProductCost SkeletonGpuDispatcher::CostOf(VpSkeleton::ProductId id) const
		{
			const auto it = m_products.find(id);
			return it == m_products.end() ? GpuProductCost() : it->second.cost;
		}

		double SkeletonGpuDispatcher::MeasuredMs(VpSkeleton::ProductId id) const
		{
			// FIX-S0-COST: the mean device ms per FRAME over all timed passes (the sum of a frame's passes), not the last single pass.
			const auto it = m_products.find(id);
			return it == m_products.end() ? 0.0 : it->second.cost.MeanFrameMs();
		}

		double SkeletonGpuDispatcher::LastPassMs(VpSkeleton::ProductId id) const
		{
			const auto it = m_products.find(id);
			return it == m_products.end() ? 0.0 : double(it->second.lastNs) / 1.0e6;
		}

		uint64_t SkeletonGpuDispatcher::PrivateBytes(VpSkeleton::Dims dims, bool laneForm, size_t targetTapSlots) const
	{
		const size_t currentSlots = m_taps.empty() ? kTapRing : m_taps.size();
		const size_t tapSlots = targetTapSlots != 0
			? (std::min<size_t>)(kMaxTapRing, (std::max<size_t>)(kTapRing, targetTapSlots))
			: currentSlots;
		uint64_t total = uint64_t(tapSlots) * 2u * uint64_t(dims.width) * dims.height * 2u;
		for (const std::unique_ptr<VpLaneProducts::IProductKernel>& k : m_kernels)
			total += k->PrivateBytes(dims, laneForm);
		return total;
	}

		uint64_t SkeletonGpuDispatcher::ActualPrivateBytes(VpSkeleton::Dims dims) const
	{
		uint64_t held = 0;
		if (dims.width == m_dims.width && dims.height == m_dims.height)
		{
			const uint64_t planeBytes = uint64_t(dims.width) * dims.height * 2u;
			for (const Tap& t : m_taps)
			{
				if (t.tap != nullptr)
					held += planeBytes;
				if (t.extended != nullptr)
					held += planeBytes;
			}
		}
		for (const std::unique_ptr<VpLaneProducts::IProductKernel>& k : m_kernels)
			held += k->ActualPrivateBytes(dims);
		return held;
	}

	std::vector<FallbackCatalog::Decision> SkeletonGpuDispatcher::Fallbacks() const
		{
			std::vector<FallbackCatalog::Decision> out;
			for (const auto& kv : m_products)
				if (!kv.second.refusal.empty())
					out.push_back(FallbackCatalog::Engaged("skeleton_gpu", kv.second.refusal + ": the product is unavailable (readers fall back)"));
			if (!m_warmupError.empty())
				out.push_back(FallbackCatalog::Engaged("skeleton_gpu", "shader warm-up failed: " + m_warmupError));
			if (!m_tapRingClampNote.empty())
			{
				MarkTapRingEngaged(this);
				out.push_back(FallbackCatalog::Engaged("skeleton tap ring", m_tapRingClampNote));
			}
			else if (ConsumeTapRingEngaged(this))
			{
				out.push_back(FallbackCatalog::Released("skeleton tap ring"));
			}
			for (const auto& k : m_kernels)
				for (const FallbackCatalog::Decision& d : k->Fallbacks())
					out.push_back(d);
			return out;
		}
	}
}
