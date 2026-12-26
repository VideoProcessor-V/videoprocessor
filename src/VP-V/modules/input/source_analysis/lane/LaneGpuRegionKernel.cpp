// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the precompiled header (libplacebo + VP-V headers only).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/RingContract.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidenceSummaryReadback.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidenceGlsl.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>

#include <algorithm>
#include <array>
#include <mutex>
#include <unordered_map>

namespace VpLaneProducts
{
	namespace
	{
		constexpr size_t kTerms = 6;             // S0..S4 and aux (u0..u5)
		constexpr size_t kP16Uavs = 2;           // P-09: strictly 2 new UAVs (u6 re_p16_block, u7 re_p16_period) -> 8 UAVs total (cs_5_0 limit)
		// Derived ring depth: P16 history (2: N-1, N-2) + current (1) + kAheadCeiling (6) = 9 slots (zero magic literals).
		constexpr size_t kP16RingSlots = static_cast<size_t>(VpSkeleton::RingWindowFrames(2u, VpSkeleton::kAheadCeiling));
		constexpr size_t kBandsTermCompact = 2;  // P10 Compact: split A, split B, blocks (N, e3, e1, e2)
		constexpr size_t kBandsTermFull = 1;     // P10 Full: split, blocks (N, e3, e1, e2)

		uint64_t Fnv1a64(const std::string& s)
		{
			uint64_t h = 0xCBF29CE484222325ull;
			for (const char ch : s)
			{
				h ^= uint8_t(ch);
				h *= 0x100000001B3ull;
			}
			return h;
		}

		// Per-slot bands-validity registry keyed by P11's re_s2 pl_tex handle so ExtractP11BandTextures
		// knows whether RegionStatsKernel::Step ran with P10 bands bound (re_have_split == 1) or without
		// (m_noBands == true -> re_s2.xyz == 0, re_s4.w == -1). Entries are cleared on Release / destruction.
		std::mutex& SlotBandsMutex()
		{
			static std::mutex m;
			return m;
		}
		std::unordered_map<const void*, bool>& SlotBandsRegistry()
		{
			static std::unordered_map<const void*, bool> reg;
			return reg;
		}
		void RecordSlotBands(const void* s2Tex, bool hasBands, std::vector<const void*>& owned)
		{
			if (s2Tex == nullptr)
				return;
			{
				std::lock_guard<std::mutex> lock(SlotBandsMutex());
				SlotBandsRegistry()[s2Tex] = hasBands;
			}
			if (std::find(owned.begin(), owned.end(), s2Tex) == owned.end())
				owned.push_back(s2Tex);
		}
		bool LookupSlotHasBands(const void* s2Tex)
		{
			if (s2Tex == nullptr)
				return false;
			std::lock_guard<std::mutex> lock(SlotBandsMutex());
			const auto it = SlotBandsRegistry().find(s2Tex);
			return it == SlotBandsRegistry().end() ? false : it->second; // LN-2: never recorded -> no bands (zeros are not bands)
		}
	}

	P11BandTextures ExtractP11BandTextures(const VpSkeleton::AcquireResult& res)
	{
		P11BandTextures out;
		if (!res.Ok() || !res.gpu.Valid())
			return out;
		if (res.gpu.textureSet != nullptr && res.gpu.index >= 0)
		{
			const auto* set11 = static_cast<const GpuProductTextures*>(res.gpu.textureSet);
			const size_t idx = static_cast<size_t>(res.gpu.index);
			out.s2 = res.gpu.ringSlot ? set11->Ring(idx, kP11BandEnergyTerm) : set11->Live(idx, kP11BandEnergyTerm);
			out.s4 = res.gpu.ringSlot ? set11->Ring(idx, kP11CoverageTerm) : set11->Live(idx, kP11CoverageTerm);
		}
		else if (res.gpu.resource != nullptr || res.gpu.view != nullptr)
		{
			out.s2 = static_cast<pl_tex>(res.gpu.resource != nullptr ? res.gpu.resource : res.gpu.view);
			out.s4 = (res.gpu.resource != nullptr && res.gpu.view != nullptr)
				? static_cast<pl_tex>(res.gpu.view) : nullptr;
		}
		if (out.s2 != nullptr && (!out.s2->params.sampleable || out.s2->params.w <= 0 || out.s2->params.h <= 0
			|| out.s2->params.format == nullptr || out.s2->params.format->num_components < 3))
			out.s2 = nullptr;
		if (out.s4 != nullptr && (!out.s4->params.sampleable || out.s4->params.w <= 0 || out.s4->params.h <= 0
			|| out.s4->params.format == nullptr || out.s4->params.format->num_components < 4))
			out.s4 = nullptr;
		out.hasBands = out.s2 != nullptr && LookupSlotHasBands(out.s2);
		return out;
	}

	void RecordP11SlotBandsForTest(const void* s2, bool hasBands)
	{
		if (s2 == nullptr)
			return;
		std::lock_guard<std::mutex> lock(SlotBandsMutex());
		SlotBandsRegistry()[s2] = hasBands;
	}

	void ForgetP11SlotBandsForTest(const void* s2)
	{
		if (s2 == nullptr)
			return;
		std::lock_guard<std::mutex> lock(SlotBandsMutex());
		SlotBandsRegistry().erase(s2);
	}

	struct RegionStatsKernel::P16Pool
	{
		struct TexPair
		{
			pl_tex block = nullptr;    // u6: re_p16_block (rgba32f, gw x gh)
			pl_tex period = nullptr;   // u7: re_p16_period (rgba32f, gw x gh)
			pl_tex forensic = nullptr; // optional 262 x 1 rgba32f (4 KB hist + 96 B smooth-step/MSB-LSB)
			int gw = 0;
			int gh = 0;
			bool hostReadable = false;
			bool hasForensic = false;
			uint64_t bytes = 0;
			uint64_t lastSeq = UINT64_MAX;   // H-02: last seq published from this slot (for GpuRegistry eviction)
			bool hasPublishedSeq = false;
		};
		std::mutex mutex;
		pl_gpu gpu = nullptr;
		bool abandoned = false;
		pl_tex forensicPartial = nullptr;   // reusable 262 x 64 rgba32f workgroup partial reduction scratch
		uint64_t partialBytes = 0;
		std::array<std::shared_ptr<TexPair>, kP16RingSlots> slots{};
		std::vector<std::shared_ptr<TexPair>> graveyard;   // M-03: replaced pairs still pinned externally (use_count > 1)
		std::vector<std::unique_ptr<TexPair>> retired;     // unpinned pairs queued for GPU-legal pl_tex_destroy

		void DestroyPartial(pl_gpu activeGpu)
		{
			if (forensicPartial != nullptr && activeGpu != nullptr && !abandoned)
				pl_tex_destroy(activeGpu, &forensicPartial);
			forensicPartial = nullptr;
			partialBytes = 0;
		}

		void DrainRetired(pl_gpu activeGpu)
		{
			// Drop any graveyard pair whose external keepAlive has been released (custom deleter pushes it to retired).
			std::vector<std::shared_ptr<TexPair>> stillPinned;
			for (std::shared_ptr<TexPair>& p : graveyard)
			{
				if (p && p.use_count() > 1)
					stillPinned.push_back(std::move(p));
			}
			graveyard.swap(stillPinned);

			for (;;)
			{
				std::vector<std::unique_ptr<TexPair>> dead;
				{
					std::lock_guard<std::mutex> lk(mutex);
					if (retired.empty())
						break;
					dead.swap(retired);
				}
				for (std::unique_ptr<TexPair>& p : dead)
				{
					if (p && activeGpu != nullptr)
					{
						if (p->block != nullptr)
							pl_tex_destroy(activeGpu, &p->block);
						if (p->period != nullptr)
							pl_tex_destroy(activeGpu, &p->period);
						if (p->forensic != nullptr)
							pl_tex_destroy(activeGpu, &p->forensic);
					}
				}
			}
		}

		void Abandon()
		{
			std::vector<std::unique_ptr<TexPair>> leftover;
			{
				std::lock_guard<std::mutex> lk(mutex);
				abandoned = true;
				gpu = nullptr;
				forensicPartial = nullptr;
				partialBytes = 0;
				leftover.swap(retired);
			}
			for (std::unique_ptr<TexPair>& p : leftover)
			{
				if (p)
				{
					p->block = nullptr;
					p->period = nullptr;
					p->forensic = nullptr;
				}
			}
			graveyard.clear();
		}
	};

	RegionStatsKernel::RegionStatsKernel() = default;

	RegionStatsKernel::~RegionStatsKernel()
	{
		if (m_summary)
			m_summary->Abandon();   // a destructor never calls libplacebo (Release(gpu) already freed it when the device was alive)
		ClearRecordedSlots();
		if (m_host != nullptr)
			VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(m_host);
		if (m_p16Pool)
		{
			m_p16Pool->Abandon();
			m_p16Pool.reset();
		}
		for (std::shared_ptr<P16Pool>& p : m_retiredPools)
			if (p)
				p->Abandon();
		m_retiredPools.clear();
	}

	void RegionStatsKernel::DrainRetiredPools(pl_gpu gpu)
	{
		if (m_retiredPools.empty())
			return;
		std::vector<std::shared_ptr<P16Pool>> remaining;
		for (std::shared_ptr<P16Pool>& pool : m_retiredPools)
		{
			if (!pool)
				continue;
			if (gpu != nullptr && pool->gpu == gpu && !pool->abandoned)
				pool->DrainRetired(gpu);
			bool hasRetired = false;
			{
				std::lock_guard<std::mutex> lk(pool->mutex);
				hasRetired = !pool->retired.empty();
			}
			if (!pool->graveyard.empty() || hasRetired)
				remaining.push_back(std::move(pool));
		}
		m_retiredPools.swap(remaining);
	}

	bool RegionStatsKernel::LastP16Output(VpUnit::CodingEvidence::GpuBlockOutput* out) const
	{
		if (m_lastP16.blockTex == nullptr || m_lastP16.periodTex == nullptr)
			return false;
		if (out)
			*out = m_lastP16;
		return true;
	}

	uint64_t RegionStatsKernel::PrivateBytes(VpSkeleton::Dims dims, bool) const
	{
		if (dims.width == 0 || dims.height == 0 || !m_p16Demand)
			return 0u;
		const int B = RegionEvidence::BlockSizeFor(int(dims.height));
		const RegionEvidence::Grid g = RegionEvidence::MakeGrid(int(dims.width), int(dims.height), B);
		const uint64_t texelBytes = uint64_t(VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RGBA32F));
		const uint64_t oneTex = uint64_t(g.gw) * uint64_t(g.gh) * texelBytes;
		uint64_t total = static_cast<uint64_t>(kP16RingSlots) * static_cast<uint64_t>(kP16Uavs) * oneTex;
		if (m_summaryDemand)
		{
			const uint64_t forensicSlotBytes = uint64_t(VpUnit::CodingEvidence::kForensicTexWidth) * texelBytes;
			const uint64_t forensicPartialBytes = uint64_t(VpUnit::CodingEvidence::kForensicTexWidth)
				* uint64_t(VpUnit::CodingEvidence::kForensicPartialGroups) * texelBytes;
			total += static_cast<uint64_t>(kP16RingSlots) * forensicSlotBytes + forensicPartialBytes;
		}
		return total + (m_summary ? m_summary->AllocatedBytes() : 0u);
	}

	uint64_t RegionStatsKernel::ActualPrivateBytes(VpSkeleton::Dims dims) const
	{
		if (m_p16AllocBytes == 0 || m_p16AllocDims.width != dims.width || m_p16AllocDims.height != dims.height)
			return 0u;
		return m_p16AllocBytes + (m_summary ? m_summary->AllocatedBytes() : 0u);
	}

	bool RegionStatsKernel::AcquireP16Slot(pl_gpu gpu, uint64_t seq, int gw, int gh, bool hostReadable, bool withForensic,
		pl_tex& outBlock, pl_tex& outPeriod, pl_tex& outForensic, pl_tex& outForensicPartial, std::shared_ptr<void>& outKeepAlive)
	{
		outBlock = nullptr;
		outPeriod = nullptr;
		outForensic = nullptr;
		outForensicPartial = nullptr;
		outKeepAlive.reset();
		if (!gpu || gw <= 0 || gh <= 0)
			return false;
		if (!m_p16Pool || m_p16Pool->abandoned || m_p16Pool->gpu != gpu)
		{
			if (m_p16Pool)
			{
				for (std::shared_ptr<P16Pool::TexPair>& s : m_p16Pool->slots)
				{
					if (s && s.use_count() > 1)
						m_p16Pool->graveyard.push_back(std::move(s));
					else
						s.reset();
				}
				if (!m_p16Pool->abandoned && m_p16Pool->gpu == gpu)
				{
					m_p16Pool->DestroyPartial(gpu);
					m_p16Pool->DrainRetired(gpu);
					if (!m_p16Pool->graveyard.empty())
						m_retiredPools.push_back(std::move(m_p16Pool));
					else
						m_p16Pool.reset();
				}
				else
				{
					// Different/dead GPU device: abandon without touching the foreign device.
					m_p16Pool->Abandon();
					m_p16Pool.reset();
				}
				m_p16AllocBytes = 0;
			}
			m_p16Pool = std::make_shared<P16Pool>();
			m_p16Pool->gpu = gpu;
		}
		else
		{
			m_p16Pool->DrainRetired(gpu);
		}
		DrainRetiredPools(gpu);
		if (withForensic)
		{
			if (m_p16Pool->forensicPartial == nullptr)
			{
				GpuTexBackend partialBackend(gpu, false);
				const VpSkeleton::TexShape partialShape{
					uint32_t(VpUnit::CodingEvidence::kForensicTexWidth),
					uint32_t(VpUnit::CodingEvidence::kForensicPartialGroups),
					VpSkeleton::TexFormat::RGBA32F };
				m_p16Pool->forensicPartial = partialBackend.Create(partialShape);
				if (!m_p16Pool->forensicPartial)
				{
					m_error = "P16 forensic partial texture: " + partialBackend.lastError;
					return false;
				}
				m_p16Pool->partialBytes = VpSkeleton::ShapeBytes(partialShape);
				m_p16AllocBytes += m_p16Pool->partialBytes;
			}
		}
		else if (m_p16Pool->forensicPartial != nullptr)
		{
			if (m_p16AllocBytes >= m_p16Pool->partialBytes)
				m_p16AllocBytes -= m_p16Pool->partialBytes;
			m_p16Pool->DestroyPartial(gpu);
		}
		std::shared_ptr<P16Pool::TexPair>& s = m_p16Pool->slots[static_cast<size_t>(seq % kP16RingSlots)];
		if (s && s->hasPublishedSeq)
		{
			if (m_host != nullptr)
				VpUnit::CodingEvidence::GpuRegistry::Instance().Erase(m_host, s->lastSeq);
			if (m_lastP16.blockTex == s->block || m_lastP16.periodTex == s->period || m_lastP16.forensicTex == s->forensic)
				m_lastP16 = VpUnit::CodingEvidence::GpuBlockOutput();
			s->hasPublishedSeq = false;
		}
		const bool needForensicMismatch = (withForensic != (s != nullptr && s->hasForensic));
		if (!s || s->block == nullptr || s->period == nullptr || s->gw != gw || s->gh != gh || s->hostReadable != hostReadable
			|| needForensicMismatch || s.use_count() > 1)
		{
			if (s)
			{
				if (m_p16AllocBytes >= s->bytes)
					m_p16AllocBytes -= s->bytes;
				if (s.use_count() > 1)
					m_p16Pool->graveyard.push_back(std::move(s));
				else
					s.reset();
				m_p16Pool->DrainRetired(gpu);
			}
			GpuTexBackend backend(gpu, hostReadable);
			const VpSkeleton::TexShape shape{ uint32_t(gw), uint32_t(gh), VpSkeleton::TexFormat::RGBA32F };
			pl_tex blk = backend.Create(shape);
			if (!blk)
			{
				m_error = "P16 u6 block texture: " + backend.lastError;
				return false;
			}
			pl_tex per = backend.Create(shape);
			if (!per)
			{
				pl_tex_destroy(gpu, &blk);
				m_error = "P16 u7 period texture: " + backend.lastError;
				return false;
			}
			pl_tex forTex = nullptr;
			uint64_t forBytes = 0;
			if (withForensic)
			{
				const VpSkeleton::TexShape forShape{ uint32_t(VpUnit::CodingEvidence::kForensicTexWidth), 1u, VpSkeleton::TexFormat::RGBA32F };
				forTex = backend.Create(forShape);
				if (!forTex)
				{
					pl_tex_destroy(gpu, &per);
					pl_tex_destroy(gpu, &blk);
					m_error = "P16 forensic summary texture: " + backend.lastError;
					return false;
				}
				forBytes = VpSkeleton::ShapeBytes(forShape);
			}
			std::unique_ptr<P16Pool::TexPair> rawPair(new P16Pool::TexPair());
			rawPair->block = blk;
			rawPair->period = per;
			rawPair->forensic = forTex;
			rawPair->gw = gw;
			rawPair->gh = gh;
			rawPair->hostReadable = hostReadable;
			rawPair->hasForensic = withForensic;
			rawPair->bytes = static_cast<uint64_t>(kP16Uavs) * VpSkeleton::ShapeBytes(shape) + forBytes;
			const uint64_t pairBytes = rawPair->bytes;
			std::weak_ptr<P16Pool> weakPool = m_p16Pool;
			s = std::shared_ptr<P16Pool::TexPair>(
				rawPair.release(),
				[weakPool](P16Pool::TexPair* p)
				{
					if (!p)
						return;
					std::unique_ptr<P16Pool::TexPair> own(p);
					if (std::shared_ptr<P16Pool> pool = weakPool.lock())
					{
						std::lock_guard<std::mutex> lk(pool->mutex);
						if (!pool->abandoned && pool->gpu != nullptr)
						{
							pool->retired.push_back(std::move(own));
							return;
						}
					}
					own->block = nullptr;
					own->period = nullptr;
					own->forensic = nullptr;
				});
			m_p16AllocBytes += pairBytes;
		}
		s->lastSeq = seq;
		s->hasPublishedSeq = true;
		outBlock = s->block;
		outPeriod = s->period;
		outForensic = s->forensic;
		outForensicPartial = m_p16Pool->forensicPartial;
		outKeepAlive = std::static_pointer_cast<void>(s);
		return true;
	}

	void RegionStatsKernel::ClearRecordedSlots()
	{
		if (m_recordedS2.empty())
			return;
		{
			std::lock_guard<std::mutex> lock(SlotBandsMutex());
			auto& reg = SlotBandsRegistry();
			for (const void* k : m_recordedS2)
				reg.erase(k);
		}
		m_recordedS2.clear();
	}

	void RegionStatsKernel::OnSlotBlitted(size_t term, const void* oldTex, const void* newTex)
	{
		if (term != kP11BandEnergyTerm || oldTex == nullptr || newTex == nullptr)
			return;
		bool found = false;
		bool hasBands = false;
		{
			std::lock_guard<std::mutex> lock(SlotBandsMutex());
			const auto& reg = SlotBandsRegistry();
			const auto it = reg.find(oldTex);
			if (it != reg.end())
			{
				found = true;
				hasBands = it->second;
			}
		}
		if (found)
			RecordSlotBands(newTex, hasBands, m_recordedS2);
	}

	void RegionStatsKernel::OnTextureReleased(const void* oldTex)
	{
		if (oldTex == nullptr)
			return;
		{
			std::lock_guard<std::mutex> lock(SlotBandsMutex());
			SlotBandsRegistry().erase(oldTex);
		}
		m_recordedS2.erase(std::remove(m_recordedS2.begin(), m_recordedS2.end(), oldTex), m_recordedS2.end());
	}

	VpSkeleton::ProductTexLayout RegionStatsKernel::Layout(VpSkeleton::Dims dims) const
	{
		const int B = RegionEvidence::BlockSizeFor(int(dims.height));
		const RegionEvidence::Grid g = RegionEvidence::MakeGrid(int(dims.width), int(dims.height), B);
		// Shift derived from BlockSizeFor(h) in {8, 16, 32, 64}: 3 for 8 px (<=720p), 4 for 16..64 px (>=768p).
		const uint8_t blockShift = B <= 8 ? uint8_t(3) : uint8_t(4);
		VpSkeleton::ProductTexLayout l;
		for (size_t t = 0; t < kTerms; ++t)
		{
			VpSkeleton::TexTerm term;
			term.shift = blockShift;
			term.fmt = VpSkeleton::TexFormat::RGBA32F;
			term.absW = uint32_t(g.gw);
			term.absH = uint32_t(g.gh);
			l.terms.push_back(term);
		}
		return l;
	}

	std::string RegionStatsKernel::HeaderGlsl() { return RegionEvidence::StatsPassTapHeaderGlsl(); }
	std::string RegionStatsKernel::BodyGlsl() { return RegionEvidence::StatsPassTapGlsl(); }

	uint64_t RegionStatsKernel::PassFingerprint()
	{
		return Fnv1a64(HeaderGlsl() + "\n" + BodyGlsl());
	}

	std::string RegionStatsKernel::FusedHeaderGlsl()
	{
		return RegionEvidence::StatsPassTapHeaderGlsl() + R"GLSL(
int p16_code(float c_q6, float scale_q6, int code_max)
{
    int v = int(floor(c_q6 * scale_q6 + 0.5));
    return clamp(v, 0, code_max);
}
)GLSL";
	}

	std::string RegionStatsKernel::FusedBodyGlsl()
	{
		std::string s = RegionEvidence::StatsPassTapGlsl();
		s = RegionEvidence::GlslReplaceOnce(s,
			"vec4 o4 = vec4(0.0, 0.0, 0.0, re_have_split != 0 ? bands.w : -1.0);",
			"vec4 o4 = vec4(0.0, 0.0, 0.0, re_have_split != 0 ? bands.w : -1.0);\n"
			"    vec4 p16_o0 = vec4(0.0);\n"
			"    vec4 p16_o1 = vec4(0.0);");
		s = RegionEvidence::GlslReplaceOnce(s,
			"float sx_y = 0.0, sy_y = 0.0, sum_nits = 0.0, sum_pq = 0.0;",
			"float sx_y = 0.0, sy_y = 0.0, sum_nits = 0.0, sum_pq = 0.0;\n"
			"        int p16_codes = re_p16_cfg.x;\n"
			"        int p16_min_step = re_p16_cfg.z;\n"
			"        int p16_max_step = re_p16_cfg.w;\n"
			"        uint p16_sum_all = 0u;\n"
			"        float p16_sum_b8 = 0.0, p16_sum_b12 = 0.0;\n"
			"        float p16_sum_b16 = 0.0, p16_sum_b24 = 0.0, p16_sum_b48 = 0.0;\n"
			"        uint p16_hash = 2166136261u;");
		s = RegionEvidence::GlslReplaceOnce(s,
			"re_accumulate(c, sum_nits, sum_pq);",
			"re_accumulate(c, sum_nits, sum_pq);\n"
			"                uint upx = uint(x);\n"
			"                uint upy = uint(y);\n"
			"                int cc = p16_code(c, re_p16_scale, p16_codes);\n"
			"                p16_hash = (p16_hash ^ uint(cc)) * 16777619u;\n"
			"                if (x + 1 < re_rect_hi.x) {\n"
			"                    int cr = p16_code(r, re_p16_scale, p16_codes);\n"
			"                    float dh = abs(float(cr - cc));\n"
			"                    p16_sum_all += uint(dh);\n"
			"                    if ((upx & 7u) == 7u) p16_sum_b8 += dh;\n"
			"                    if ((upx % 12u) == 11u) p16_sum_b12 += dh;\n"
			"                    if ((upx & 15u) == 15u) p16_sum_b16 += dh;\n"
			"                    if ((upx % 24u) == 23u) p16_sum_b24 += dh;\n"
			"                    if ((upx % 48u) == 47u) p16_sum_b48 += dh;\n"
			"                }\n"
			"                if (y + 1 < re_rect_hi.y) {\n"
			"                    int cd = p16_code(d, re_p16_scale, p16_codes);\n"
			"                    float dv = abs(float(cd - cc));\n"
			"                    p16_sum_all += uint(dv);\n"
			"                    if ((upy & 7u) == 7u) p16_sum_b8 += dv;\n"
			"                    if ((upy % 12u) == 11u) p16_sum_b12 += dv;\n"
			"                    if ((upy & 15u) == 15u) p16_sum_b16 += dv;\n"
			"                    if ((upy % 24u) == 23u) p16_sum_b24 += dv;\n"
			"                    if ((upy % 48u) == 47u) p16_sum_b48 += dv;\n"
			"                }");
		s = RegionEvidence::GlslReplaceOnce(s,
			"o4.z = re_visibility_mean(o0.x);",
			"o4.z = re_visibility_mean(o0.x);\n"
			"        int p16_band_edges = 0;\n"
			"        int p16_flat_blocks = 0;\n"
			"        for (int sby = a0.y; sby + 8 <= a1.y; sby += 8) {\n"
			"            for (int sbx = a0.x; sbx + 8 <= a1.x; sbx += 8) {\n"
			"                int b_lo = p16_codes;\n"
			"                int b_hi = 0;\n"
			"                for (int yy = 0; yy < 8; ++yy) {\n"
			"                    for (int xx = 0; xx < 8; ++xx) {\n"
			"                        int bv = p16_code(re_y(ivec2(sbx + xx, sby + yy)), re_p16_scale, p16_codes);\n"
			"                        b_lo = min(b_lo, bv);\n"
			"                        b_hi = max(b_hi, bv);\n"
			"                    }\n"
			"                }\n"
			"                if (b_hi == b_lo) {\n"
			"                    p16_flat_blocks += 1;\n"
			"                } else if (b_hi - b_lo <= p16_max_step) {\n"
			"                    bool two_levels = true;\n"
			"                    for (int yy = 0; yy < 8 && two_levels; ++yy) {\n"
			"                        for (int xx = 0; xx < 8; ++xx) {\n"
			"                            int bv = p16_code(re_y(ivec2(sbx + xx, sby + yy)), re_p16_scale, p16_codes);\n"
			"                            if (bv != b_lo && bv != b_hi) {\n"
			"                                two_levels = false;\n"
			"                                break;\n"
			"                            }\n"
			"                        }\n"
			"                    }\n"
			"                    if (two_levels) {\n"
			"                        p16_flat_blocks += 1;\n"
			"                        if (b_hi - b_lo >= p16_min_step)\n"
			"                            p16_band_edges += 1;\n"
			"                    }\n"
			"                }\n"
			"            }\n"
			"        }\n"
			"        p16_o0 = vec4(float(p16_sum_all), p16_sum_b16, float(p16_band_edges * 256 + p16_flat_blocks), float(p16_hash & 0x00FFFFFFu));\n"
			"        p16_o1 = vec4(p16_sum_b8, p16_sum_b12, p16_sum_b24, p16_sum_b48);");
		s = RegionEvidence::GlslReplaceOnce(s,
			"imageStore(re_s5, blk, vec4(0.0));",
			"imageStore(re_s5, blk, vec4(0.0));\n"
			"    imageStore(re_p16_block, blk, p16_o0);\n"
			"    imageStore(re_p16_period, blk, p16_o1);");
		return s;
	}

	uint64_t RegionStatsKernel::FusedPassFingerprint()
	{
		return Fnv1a64(FusedHeaderGlsl() + "\n" + FusedBodyGlsl());
	}

	std::string RegionStatsKernel::ForensicAccumHeaderGlsl()
	{
		return R"GLSL(
shared uint wg_hist[1024];
shared uint wg_lat[24];

int re_forensic_code10(ivec2 p)
{
    ivec2 q = clamp(p, re_rect_lo, re_rect_hi - ivec2(1));
    float q6 = floor(texelFetch(re_src, q, 0).x * 65535.0 + 0.5) / 64.0;
    return clamp(int(floor(q6 + 0.5)), 0, 1023);
}

bool re_forensic_overlay(ivec2 p)
{
    ivec2 b = clamp(p / max(re_block, 1), ivec2(0), re_grid - ivec2(1));
    return texelFetch(re_s5_srv, b, 0).x > 0.5;
}
)GLSL";
	}

	std::string RegionStatsKernel::ForensicAccumBodyGlsl()
	{
		return R"GLSL(
uint li = gl_LocalInvocationIndex;
for (uint k = li; k < 1024u; k += 256u)
    wg_hist[k] = 0u;
if (li < 24u)
    wg_lat[li] = 0u;
barrier();

int wg_id = int(gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x);
int stride_x = int(gl_NumWorkGroups.x) * 16;
int stride_y = int(gl_NumWorkGroups.y) * 16;
int start_x = re_rect_lo.x + int(gl_GlobalInvocationID.x);
int start_y = re_rect_lo.y + int(gl_GlobalInvocationID.y);

for (int y = start_y; y < re_rect_hi.y; y += stride_y) {
    for (int x = start_x; x < re_rect_hi.x; x += stride_x) {
        if (re_forensic_overlay(ivec2(x, y)))
            continue;
        int cc = re_forensic_code10(ivec2(x, y));
        atomicAdd(wg_hist[cc], 1u);
        if (cc != 0 && cc != 16 && cc != 64 && cc != 940 && cc != 1023) {
            int cell = ((cc >> 8) & 3) * 4 + (cc & 3);
            atomicAdd(wg_lat[8 + cell], 1u);
        }
        if (x > re_rect_lo.x && x + 1 < re_rect_hi.x && y > re_rect_lo.y && y + 1 < re_rect_hi.y) {
            if (!re_forensic_overlay(ivec2(x + 1, y))) {
                int cl = re_forensic_code10(ivec2(x - 1, y));
                int cr = re_forensic_code10(ivec2(x + 1, y));
                int cu = re_forensic_code10(ivec2(x, y - 1));
                int cd = re_forensic_code10(ivec2(x, y + 1));
                int cru = re_forensic_code10(ivec2(x + 1, y - 1));
                int crd = re_forensic_code10(ivec2(x + 1, y + 1));
                int adx = abs(cr - cc);
                int d2x = abs(cr - 2 * cc + cl);
                int d2y = abs(cd - 2 * cc + cu);
                int ady0 = abs(cd - cu);
                int ady1 = abs(crd - cru);
                if (adx >= 1 && adx <= 8 && max(d2x, d2y) <= adx && ady0 <= 4 && ady1 <= 4)
                    atomicAdd(wg_lat[adx - 1], 1u);
            }
        }
    }
}
barrier();

if (wg_id < re_out_size.y) {
    for (uint col = li; col < 262u; col += 256u) {
        if (int(col) < re_out_size.x) {
            uint base = col * 4u;
            vec4 packed;
            if (col < 256u) {
                packed = vec4(float(wg_hist[base + 0u]), float(wg_hist[base + 1u]),
                              float(wg_hist[base + 2u]), float(wg_hist[base + 3u]));
            } else {
                uint lb = (col - 256u) * 4u;
                packed = vec4(float(wg_lat[lb + 0u]), float(wg_lat[lb + 1u]),
                              float(wg_lat[lb + 2u]), float(wg_lat[lb + 3u]));
            }
            imageStore(re_forensic_part, ivec2(int(col), wg_id), packed);
        }
    }
}
)GLSL";
	}

	std::string RegionStatsKernel::ForensicReduceBodyGlsl()
	{
		return R"GLSL(
int col = int(gl_GlobalInvocationID.x);
if (col < re_reduce_cfg.x) {
    vec4 acc = vec4(0.0);
    for (int r = 0; r < re_reduce_cfg.y; ++r)
        acc += texelFetch(re_forensic_part_srv, ivec2(col, r), 0);
    imageStore(re_forensic_out, ivec2(col, 0), acc);
}
)GLSL";
	}


	void RegionStatsKernel::SetDisplayFacts(int transfer, double sdrWhiteNits, const RegionEvidence::VisibilityParams& vis)
	{
		m_transfer = transfer;
		m_sdrWhite = sdrWhiteNits;
		m_vis = vis;
		m_defaultFacts = false;
	}

	bool RegionStatsKernel::EnsureDummy(pl_gpu gpu)
	{
		if (m_dummy)
			return true;
		if (m_store == nullptr || gpu == nullptr)
		{
			m_error = "no texture store for the bands stand-in";
			return false;
		}
		const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		m_dummy = m_store->Rgba32f(this, 0, 1, 1, zero, false);
		if (!m_dummy)
			m_error = "no rgba32f stand-in texture: " + m_store->LastError();
		return m_dummy != nullptr;
	}

	bool RegionStatsKernel::Prepare(pl_gpu gpu, pl_dispatch, VpSkeleton::Dims)
	{
		m_header = FusedHeaderGlsl();
		m_body = FusedBodyGlsl();
		if (!EnsureDummy(gpu))
			return false;   // m_error says why
		m_error.clear();
		return true;
	}

	bool RegionStatsKernel::WarmUp(pl_gpu gpu, pl_dispatch dispatch, VpSkeleton::Dims dims,
		const WarmUpScratch& scratch, std::string& error)
	{
		error.clear();
		if (!gpu || !dispatch || !scratch.tapB)
		{
			error = "P11 warm-up: missing GPU, dispatch, or scratch tap plane";
			return false;
		}
		if (m_header.empty())
		{
			m_header = FusedHeaderGlsl();
			m_body = FusedBodyGlsl();
		}
		if (!EnsureDummy(gpu))
		{
			error = "P11 warm-up: " + m_error;
			return false;
		}
		const bool withP16 = m_p16Demand;
		const size_t needOutputs = withP16 ? (kTerms + kP16Uavs) : kTerms;
		for (size_t i = 0; i < needOutputs; ++i)
		{
			if (!scratch.rgba32f[i])
			{
				error = "P11 warm-up: missing scratch output texture";
				return false;
			}
		}
		// Derived minimum block size for the scratch tap plane (BlockSizeFor(16) = 8 <= kTapEdge = 16).
		const int block = RegionEvidence::BlockSizeFor(WarmUpScratch::kTapEdge);
		const int frame[2] = { block, block }, lo[2] = { 0, 0 }, hi[2] = { block, block };
		const int transfer = m_transfer, haveSplit = 0;
		const float vis[4] = { float(m_sdrWhite), float(m_vis.displayPeakNits), float(m_vis.kneeShare), float(m_vis.weber) };
		const float dark = float(m_vis.darkNits);
		const VpUnit::CodingEvidence::BitDepthLaw p16Law = VpUnit::CodingEvidence::BitDepthConfig(m_sourceBits);
		const int p16Cfg[4] = { p16Law.codeMax, p16Law.axisScale, p16Law.minBandStep, p16Law.maxBandStep };
		const float p16Scale = p16Law.scaleFromQ6;
		const pl_shader_var vars[10] = { { pl_var_ivec2("re_frame"), frame, true }, { pl_var_ivec2("re_rect_lo"), lo, true },
			{ pl_var_ivec2("re_rect_hi"), hi, true }, { pl_var_int("re_block"), &block, true },
			{ pl_var_int("re_transfer"), &transfer, true }, { pl_var_int("re_have_split"), &haveSplit, true },
			{ pl_var_vec4("re_vis"), vis, true }, { pl_var_float("re_dark"), &dark, true },
			{ pl_var_ivec4("re_p16_cfg"), p16Cfg, true }, { pl_var_float("re_p16_scale"), &p16Scale, true } };
		const pl_shader_desc desc[10] = { VpvGpu::Sampled("re_src", scratch.tapB), VpvGpu::Sampled("re_bands", m_dummy),
			VpvGpu::Storage("re_s0", scratch.rgba32f[0]), VpvGpu::Storage("re_s1", scratch.rgba32f[1]),
			VpvGpu::Storage("re_s2", scratch.rgba32f[2]), VpvGpu::Storage("re_s3", scratch.rgba32f[3]),
			VpvGpu::Storage("re_s4", scratch.rgba32f[4]), VpvGpu::Storage("re_s5", scratch.rgba32f[5]),
			VpvGpu::Storage("re_p16_block", withP16 ? scratch.rgba32f[6] : nullptr),
			VpvGpu::Storage("re_p16_period", withP16 ? scratch.rgba32f[7] : nullptr) };
		const std::string p11Header = withP16 ? std::string() : HeaderGlsl();
		const std::string p11Body = withP16 ? std::string() : BodyGlsl();
		const char* passName = withP16 ? "VideoProcessor P11+P16 region block statistics and coding evidence"
			: "VideoProcessor P11 region block statistics";
		const std::string& passHeader = withP16 ? m_header : p11Header;
		const std::string& passBody = withP16 ? m_body : p11Body;
		const int passDescs = withP16 ? 10 : 8;
		const int passVars = withP16 ? 10 : 8;
		if (!VpvGpu::Pass(dispatch, passName, passHeader, passBody.c_str(),
			desc, passDescs, vars, passVars, 1, 1, 0, 8, 8, nullptr))
		{
			error = withP16 ? "P11+P16 warm-up: fused stats pass failed to build or dispatch"
				: "P11 warm-up: stats pass failed to build or dispatch";
			return false;
		}
		// A2 / F17: at <=720p, lane P10 runs on a coarser integer-multiple block lattice (B=16 vs P11 B=8),
		// so warm up the nested-bands shader variant on the same 1x1 scratch to avoid a Frame-1 compile hitch.
		if (dims.height > 0u)
		{
			const int frameB = RegionEvidence::BlockSizeFor(int(dims.height));
			const int frameP10B = GrainSplit::Gpu::BlockFor(GrainSplit::Gpu::LumaSplitScaleForHeight(int(dims.height)));
			if (frameP10B > frameB && (frameP10B % frameB) == 0)
			{
				const std::string nestedBody = RegionEvidence::GlslReplaceOnce(passBody,
					"texelFetch(re_bands, blk, 0).zwyx",
					"texelFetch(re_bands, min((blk * re_block) / re_band_block, textureSize(re_bands, 0) - ivec2(1)), 0).zwyx");
				pl_shader_var nVars[11];
				int nVarCount = 0;
				for (int vi = 0; vi < passVars; ++vi)
					nVars[nVarCount++] = vars[vi];
				nVars[nVarCount++] = { pl_var_int("re_band_block"), &frameP10B, true };
				if (!VpvGpu::Pass(dispatch, passName, passHeader, nestedBody.c_str(),
					desc, passDescs, nVars, nVarCount, 1, 1, 0, 8, 8, nullptr))
				{
					error = withP16 ? "P11+P16 warm-up: nested-bands fused stats pass failed to build or dispatch"
						: "P11 warm-up: nested-bands stats pass failed to build or dispatch";
					return false;
				}
			}
		}
		if (withP16 && m_summaryDemand)
		{
			const int grid1[2] = { 1, 1 }, out1[2] = { 1, 1 }, red1[2] = { 1, 1 };
			const pl_shader_var fVars[5] = { { pl_var_ivec2("re_rect_lo"), lo, true },
				{ pl_var_ivec2("re_rect_hi"), hi, true }, { pl_var_int("re_block"), &block, true },
				{ pl_var_ivec2("re_grid"), grid1, true }, { pl_var_ivec2("re_out_size"), out1, true } };
			const pl_shader_desc fDesc[3] = { VpvGpu::Sampled("re_src", scratch.tapB),
				VpvGpu::Sampled("re_s5_srv", scratch.rgba32f[5]),
				VpvGpu::Storage("re_forensic_part", scratch.rgba32f[6]) };
			const std::string fHdr = ForensicAccumHeaderGlsl();
			const std::string fBody = ForensicAccumBodyGlsl();
			constexpr size_t kForensicShmem = sizeof(uint32_t) * VpUnit::CodingEvidence::kForensicTotalWords;
			if (!VpvGpu::Pass(dispatch, "VideoProcessor P16 forensic workgroup-LDS histogram and smooth-step lattice",
				fHdr, fBody.c_str(), fDesc, 3, fVars, 5, 1, 1, kForensicShmem, 16, 16, nullptr))
			{
				error = "P11+P16 warm-up: forensic workgroup-LDS pass failed to build or dispatch";
				return false;
			}
			const pl_shader_var rVars[1] = { { pl_var_ivec2("re_reduce_cfg"), red1, true } };
			const pl_shader_desc rDesc[2] = { VpvGpu::Sampled("re_forensic_part_srv", scratch.rgba32f[6]),
				VpvGpu::Storage("re_forensic_out", scratch.rgba32f[7]) };
			const std::string rBody = ForensicReduceBodyGlsl();
			if (!VpvGpu::Pass(dispatch, "VideoProcessor P16 forensic workgroup reduction",
				std::string(), rBody.c_str(), rDesc, 2, rVars, 1, 1, 1, 0, 256, 1, nullptr))
			{
				error = "P11+P16 warm-up: forensic reduction pass failed to build or dispatch";
				return false;
			}
		}
		return true;
	}

	bool RegionStatsKernel::Fail(KernelContext& c, const std::string& why)
	{
		m_error = why;
		c.error = why;
		return false;
	}

	bool RegionStatsKernel::Step(KernelContext& c, uint32_t step)
	{
		if (step != 0)
			return Fail(c, "P11 has one pass");
		VPV_COMPUTE_ONCE_AT("U4", c.seq, ::ComputeOnce::Variant(c.dims.width, c.dims.height));
		if (m_header.empty())
		{
			m_header = FusedHeaderGlsl();
			m_body = FusedBodyGlsl();
		}
		const int w = int(c.dims.width), h = int(c.dims.height);
		if (w <= 0 || h <= 0)
			return Fail(c, "P11: empty frame");
		if (!c.extended || int(c.extended->params.w) != w || int(c.extended->params.h) != h)
			return Fail(c, "P11: the extended tap plane is missing or has another size");
		if (c.outCount < kTerms)
			return Fail(c, "P11: the slot has fewer than 6 textures");
		const int B = RegionEvidence::BlockSizeFor(h);
		const RegionEvidence::Grid g = RegionEvidence::MakeGrid(w, h, B);
		for (size_t t = 0; t < kTerms; ++t)
			if (!c.out[t] || c.out[t]->params.w != g.gw || c.out[t]->params.h != g.gh)
				return Fail(c, "P11: an output grid does not match the block grid");

		// P10's blocks: usable when present in either Compact (term 2) or Full (term 1) storage on the same block grid
		// or on a coarser integer-multiple nested P10 lattice (A2 / F17: at <=720p, lane P10 uses LumaSplitScaleForHeight >= 1.0
		// -> B=16 while P11 keeps RegionEvidence::BlockSizeFor(h)=8, so p10B % B == 0).
		pl_tex bands = nullptr;
		int bandBlock = B;
		std::string why;
		const GpuInput* p10 = c.Input(VpSkeleton::kP10GrainSplit);
		if (p10 == nullptr || p10->missing)
			why = "the grain split (P10) has no content for this frame";
		else
		{
			pl_tex b = p10->Term(kBandsTermCompact);
			if (b == nullptr)
				b = p10->Term(kBandsTermFull);
			const int p10B = GrainSplit::Gpu::BlockFor(GrainSplit::Gpu::LumaSplitScaleForHeight(h));
			const RegionEvidence::Grid p10Grid = RegionEvidence::MakeGrid(w, h, p10B);
			if (b == nullptr)
				why = "the grain split (P10) has no block energy texture";
			else if (b->params.format == nullptr || b->params.format->num_components < 4)
				why = "the grain split (P10) is on another block grid";
			else if (b->params.w == g.gw && b->params.h == g.gh)
			{
				bands = b;
				bandBlock = B;
			}
			else if (p10B > B && (p10B % B) == 0 && b->params.w == p10Grid.gw && b->params.h == p10Grid.gh)
			{
				bands = b;
				bandBlock = p10B;
			}
			else
				why = "the grain split (P10) is on another block grid";
		}
		m_noBands = bands == nullptr;
		m_bandsWhy = why;
		if (bands == nullptr)
		{
			if (!EnsureDummy(c.gpu))
				return Fail(c, "P11: no bands stand-in texture");
			bands = m_dummy;
		}

		// G8 / H-01: resolve canonical sourceBits from KernelContext (P13 GPU tap or CPU SourceFrameView) first,
		// else SourcePlanes::Find(host, seq), else fall back visibly to m_sourceBits (Rule 4: never silent).
		int sourceBits = m_sourceBits;
		bool canonicalSourceBits = false;
		if (c.sourceBits == 8 || c.sourceBits == 10 || c.sourceBits == 12)
		{
			sourceBits = c.sourceBits;
			canonicalSourceBits = true;
		}
		else if (m_host != nullptr)
		{
			const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> p13 = Vpv::Capture::SourcePlanes::Find(m_host, c.seq);
			if (p13)
			{
				const int bits = p13->sourceBits > 0 ? p13->sourceBits
					: (p13->repr.bits.color_depth > 0 ? p13->repr.bits.color_depth : p13->repr.bits.sample_depth);
				if (bits >= 8 && bits <= 12)
				{
					sourceBits = bits;
					canonicalSourceBits = true;
				}
			}
		}
		m_sourceBitsDefaulted = !canonicalSourceBits;
		if (!canonicalSourceBits)
			++m_sourceBitsFallbacks;
		const VpUnit::CodingEvidence::BitDepthLaw p16Law = VpUnit::CodingEvidence::BitDepthConfig(sourceBits);

		// G4 / P-09: allocate/reuse the 2 fused P16 UAVs (u6 re_p16_block, u7 re_p16_period) on the same grid (total 8 UAVs).
		const bool hostReadable = c.out[0] != nullptr && c.out[0]->params.host_readable;
		pl_tex p16BlockTex = nullptr;
		pl_tex p16PeriodTex = nullptr;
		pl_tex p16ForensicTex = nullptr;
		pl_tex p16ForensicPartial = nullptr;
		std::shared_ptr<void> p16KeepAlive;
		const bool withP16 = m_p16Demand;   // CE-1: no consumer = the P11-only pass, no P16 slot, nothing published
		const bool withForensic = withP16 && m_summaryDemand;
		if (withP16)
		{
			if (!AcquireP16Slot(c.gpu, c.seq, g.gw, g.gh, hostReadable, withForensic,
				p16BlockTex, p16PeriodTex, p16ForensicTex, p16ForensicPartial, p16KeepAlive))
				return Fail(c, m_error.empty() ? "P11+P16: failed to allocate fused P16 textures" : m_error);
			m_p16AllocDims = c.dims;
		}

		const RegionEvidence::Rect pic = RegionEvidence::PictureOrFrame(c.picture, w, h);
		const int frame[2] = { w, h }, lo[2] = { pic.left, pic.top }, hi[2] = { pic.right, pic.bottom };
		const int block = B, transfer = m_transfer, haveSplit = m_noBands ? 0 : 1;
		const float vis[4] = { float(m_sdrWhite), float(m_vis.displayPeakNits), float(m_vis.kneeShare), float(m_vis.weber) };
		const float dark = float(m_vis.darkNits);
		const int p16Cfg[4] = { p16Law.codeMax, p16Law.axisScale, p16Law.minBandStep, p16Law.maxBandStep };
		const float p16Scale = p16Law.scaleFromQ6;
		const bool nestedBands = !m_noBands && bandBlock != B;
		pl_shader_var vars[11];
		int passVars = 0;
		vars[passVars++] = { pl_var_ivec2("re_frame"), frame, true };
		vars[passVars++] = { pl_var_ivec2("re_rect_lo"), lo, true };
		vars[passVars++] = { pl_var_ivec2("re_rect_hi"), hi, true };
		vars[passVars++] = { pl_var_int("re_block"), &block, true };
		vars[passVars++] = { pl_var_int("re_transfer"), &transfer, true };
		vars[passVars++] = { pl_var_int("re_have_split"), &haveSplit, true };
		vars[passVars++] = { pl_var_vec4("re_vis"), vis, true };
		vars[passVars++] = { pl_var_float("re_dark"), &dark, true };
		if (withP16)
		{
			vars[passVars++] = { pl_var_ivec4("re_p16_cfg"), p16Cfg, true };
			vars[passVars++] = { pl_var_float("re_p16_scale"), &p16Scale, true };
		}
		if (nestedBands)
			vars[passVars++] = { pl_var_int("re_band_block"), &bandBlock, true };
		// Strictly 2 SRVs + 8 UAVs (u0..u5 P11 bit-identical + u6..u7 P16) = exact D3D11 cs_5_0 8-UAV ceiling (P-09).
		const pl_shader_desc desc[10] = { VpvGpu::Sampled("re_src", c.extended), VpvGpu::Sampled("re_bands", bands),
			VpvGpu::Storage("re_s0", c.out[0]), VpvGpu::Storage("re_s1", c.out[1]), VpvGpu::Storage("re_s2", c.out[2]),
			VpvGpu::Storage("re_s3", c.out[3]), VpvGpu::Storage("re_s4", c.out[4]), VpvGpu::Storage("re_s5", c.out[5]),
			VpvGpu::Storage("re_p16_block", p16BlockTex), VpvGpu::Storage("re_p16_period", p16PeriodTex) };
		// The P11-only pass is the pure P11 source: the fused source is that text plus the P16 lines, so u0..u5 are identical.
		const std::string p11Header = withP16 ? std::string() : HeaderGlsl();
		const std::string p11Body = withP16 ? std::string() : BodyGlsl();
		const char* passName = withP16 ? "VideoProcessor P11+P16 region block statistics and coding evidence"
			: "VideoProcessor P11 region block statistics";
		const std::string& passHeader = withP16 ? m_header : p11Header;
		const std::string& baseBody = withP16 ? m_body : p11Body;
		std::string nestedBody;
		if (nestedBands)
		{
			nestedBody = RegionEvidence::GlslReplaceOnce(baseBody,
				"texelFetch(re_bands, blk, 0).zwyx",
				"texelFetch(re_bands, min((blk * re_block) / re_band_block, textureSize(re_bands, 0) - ivec2(1)), 0).zwyx");
		}
		const std::string& passBody = nestedBands ? nestedBody : baseBody;
		const int passDescs = withP16 ? 10 : 8;
		if (!VpvGpu::Pass(c.dispatch, passName, passHeader, passBody.c_str(),
				desc, passDescs, vars, passVars, (g.gw + 7) / 8, (g.gh + 7) / 8, 0, 8, 8, c.timer))
		{
			RecordSlotBands(c.out[kP11BandEnergyTerm], false, m_recordedS2);
			return Fail(c, withP16 ? "P11: the fused P11+P16 stats pass failed to build or dispatch"
				: "P11: the P11 stats pass failed to build or dispatch");
		}
		RecordSlotBands(c.out[kP11BandEnergyTerm], !m_noBands, m_recordedS2);
		if (!withP16)
			return true;

		if (withForensic && p16ForensicTex != nullptr && p16ForensicPartial != nullptr)
		{
			const int gridSize[2] = { g.gw, g.gh };
			const int outSize[2] = { VpUnit::CodingEvidence::kForensicTexWidth, VpUnit::CodingEvidence::kForensicPartialGroups };
			const pl_shader_var fVars[5] = { { pl_var_ivec2("re_rect_lo"), lo, true },
				{ pl_var_ivec2("re_rect_hi"), hi, true }, { pl_var_int("re_block"), &block, true },
				{ pl_var_ivec2("re_grid"), gridSize, true }, { pl_var_ivec2("re_out_size"), outSize, true } };
			// Strictly 2 SRVs (re_src, re_s5 overlay mask) + 1 UAV + 1 CBV (<= 14 D3D11 CBVs, <= 8 UAVs) + 4192 B LDS.
			const pl_shader_desc fDesc[3] = { VpvGpu::Sampled("re_src", c.extended),
				VpvGpu::Sampled("re_s5_srv", c.out[5]),
				VpvGpu::Storage("re_forensic_part", p16ForensicPartial) };
			const std::string fHdr = ForensicAccumHeaderGlsl();
			const std::string fBody = ForensicAccumBodyGlsl();
			constexpr size_t kForensicShmem = sizeof(uint32_t) * VpUnit::CodingEvidence::kForensicTotalWords;
			const bool accumOk = VpvGpu::Pass(c.dispatch,
				"VideoProcessor P16 forensic workgroup-LDS histogram and smooth-step lattice",
				fHdr, fBody.c_str(), fDesc, 3, fVars, 5, 8, 8, kForensicShmem, 16, 16, c.timer);
			bool reduceOk = false;
			if (accumOk)
			{
				const pl_shader_var rVars[1] = { { pl_var_ivec2("re_reduce_cfg"), outSize, true } };
				const pl_shader_desc rDesc[2] = { VpvGpu::Sampled("re_forensic_part_srv", p16ForensicPartial),
					VpvGpu::Storage("re_forensic_out", p16ForensicTex) };
				const std::string rBody = ForensicReduceBodyGlsl();
				reduceOk = VpvGpu::Pass(c.dispatch, "VideoProcessor P16 forensic workgroup reduction",
					std::string(), rBody.c_str(), rDesc, 2, rVars, 1, 2, 1, 0, 256, 1, c.timer);
			}
			if (!accumOk || !reduceOk)
				p16ForensicTex = nullptr;
		}

		VpUnit::CodingEvidence::GpuBlockOutput p16Out;
		p16Out.blockTex = const_cast<void*>(static_cast<const void*>(p16BlockTex));
		p16Out.periodTex = const_cast<void*>(static_cast<const void*>(p16PeriodTex));
		p16Out.forensicTex = const_cast<void*>(static_cast<const void*>(p16ForensicTex));
		p16Out.seq = c.seq;
		p16Out.epoch = c.epoch;
		p16Out.width = c.dims.width;
		p16Out.height = c.dims.height;
		p16Out.gridW = static_cast<uint32_t>(g.gw);
		p16Out.gridH = static_cast<uint32_t>(g.gh);
		p16Out.blockSize = B;
		p16Out.sourceBits = p16Law.sourceBits;
		p16Out.rectLeft = pic.left;
		p16Out.rectTop = pic.top;
		p16Out.rectRight = pic.right;
		p16Out.rectBottom = pic.bottom;
		p16Out.keepAlive = std::move(p16KeepAlive);
		m_lastP16 = p16Out;
		if (m_host != nullptr)
			VpUnit::CodingEvidence::GpuRegistry::Instance().Publish(m_host, p16Out);
		// FP3: the one CPU summary of this frame's P16 grids, read back without waiting (copy ordered right after the pass that wrote them).
		if (m_summaryDemand && m_host != nullptr)
		{
			if (!m_summary)
				m_summary.reset(new VpUnit::CodingEvidence::SummaryReadback());
			if (m_summary->Prepare(c.gpu, g.gw, g.gh))
			{
				m_summary->Submit(m_host, p16Out);
				m_summary->Poll(m_host);
			}
		}
		return true;
	}

	void RegionStatsKernel::Release(pl_gpu gpu)
	{
		if (m_summary)
		{
			m_summary->Release(m_host);
			m_summary.reset();
		}
		ClearRecordedSlots();
		ReleaseP16(gpu);
		if (m_store != nullptr)
			m_store->Forget(this);   // the store destroys the stand-in
		m_dummy = nullptr;
	}

	void RegionStatsKernel::SetOptionalOutputDemand(bool wanted)
	{
		if (wanted == m_p16Demand)
			return;
		m_p16Demand = wanted;
		if (!wanted)
			ReleaseP16(m_p16Pool ? m_p16Pool->gpu : nullptr);
	}

	void RegionStatsKernel::SetSummaryDemand(bool wanted)
	{
		if (wanted == m_summaryDemand)
			return;
		m_summaryDemand = wanted;
		if (!wanted && m_summary)
		{
			m_summary->Release(m_host);   // the staging is freed at once; the registry's summaries stay until their host is cleared
			m_summary.reset();
		}
	}

	std::string RegionStatsKernel::StatusNote() const
	{
		return m_p16Demand ? std::string() : std::string("P16 GPU pass idle: no consumer");
	}

	void RegionStatsKernel::ReleaseP16(pl_gpu gpu)
	{
		if (m_summary)
		{
			m_summary->Release(m_host);   // the summary follows the P16 pass: no pass, nothing to read back
			m_summary.reset();
		}
		if (m_host != nullptr)
			VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(m_host);
		m_lastP16 = VpUnit::CodingEvidence::GpuBlockOutput();
		if (m_p16Pool)
		{
			// H-02 / M-03: move externally-pinned slots (use_count > 1) to graveyard instead of calling pl_tex_destroy
			// while an external keepAlive still references them; retain the retiring pool WITHOUT calling Abandon() while
			// pl_gpu is alive so DrainRetired(gpu) / later Release(gpu) destroys every pl_tex once external pins drop.
			for (std::shared_ptr<P16Pool::TexPair>& s : m_p16Pool->slots)
			{
				if (s && s.use_count() > 1)
					m_p16Pool->graveyard.push_back(std::move(s));
				else
					s.reset();
			}
			if (gpu != nullptr && m_p16Pool->gpu == gpu && !m_p16Pool->abandoned)
			{
				m_p16Pool->DestroyPartial(gpu);
				m_p16Pool->DrainRetired(gpu);
				if (!m_p16Pool->graveyard.empty())
					m_retiredPools.push_back(std::move(m_p16Pool));
				else
					m_p16Pool.reset();
			}
			else
			{
				m_p16Pool->Abandon();
				m_p16Pool.reset();
			}
		}
		DrainRetiredPools(gpu);
		m_p16AllocDims = VpSkeleton::Dims{ 0, 0 };
		m_p16AllocBytes = 0;
	}

	void RegionStatsKernel::Abandon()
	{
		// M-01: dead-device teardown — abandon all P16 pools and clear static pointers without calling libplacebo.
		if (m_summary)
		{
			m_summary->Abandon();
			m_summary.reset();
		}
		ClearRecordedSlots();
		if (m_host != nullptr)
			VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(m_host);
		m_lastP16 = VpUnit::CodingEvidence::GpuBlockOutput();
		if (m_p16Pool)
		{
			m_p16Pool->Abandon();
			m_p16Pool.reset();
		}
		for (std::shared_ptr<P16Pool>& p : m_retiredPools)
			if (p)
				p->Abandon();
		m_retiredPools.clear();
		m_p16AllocDims = VpSkeleton::Dims{ 0, 0 };
		m_p16AllocBytes = 0;
		m_store = nullptr;
		m_dummy = nullptr;
	}

	std::vector<FallbackCatalog::Decision> RegionStatsKernel::Fallbacks() const
	{
		std::vector<FallbackCatalog::Decision> out;
		if (m_noBands)
			out.push_back(FallbackCatalog::Engaged("region_stats_bands",
				"P11 without bands: " + m_bandsWhy + "; grain, texture, ringing and banding read as unknown"));
		else
			out.push_back(FallbackCatalog::Released("region_stats_bands"));
		if (m_defaultFacts)
			out.push_back(FallbackCatalog::Engaged("region_stats_display",
				"display facts: defaults (SDR gamma, SDR white " + std::to_string(int(m_sdrWhite)) + " nits, display peak " +
				std::to_string(int(m_vis.displayPeakNits)) + " nits) until the light level unit supplies them"));
		else
			out.push_back(FallbackCatalog::Released("region_stats_display"));
		if (m_sourceBitsDefaulted)
			out.push_back(FallbackCatalog::Engaged("region_stats_source_bits",
				"P16 source bit depth defaulted to " + std::to_string(m_sourceBits) + "-bit (tap & P13 had no canonical sourceBits)"));
		else
			out.push_back(FallbackCatalog::Released("region_stats_source_bits"));
		return out;
	}
}
