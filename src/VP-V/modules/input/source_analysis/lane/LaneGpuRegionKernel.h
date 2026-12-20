// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// 70b G3 / 15c C3: GPU kernel of P11 (region block statistics) for SkeletonGpuDispatcher: one compute pass over the extended
// tap plane + P10 block energies (both Compact term 2 and Full term 1) -> 6 rgba32f grids (S0..S4, aux; 96 B/cell).
// Visible downgrades (Fallbacks()): "P11 without bands" (re_have_split = 0) and "display facts: defaults".

#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace VpSkeleton { struct AcquireResult; }
namespace VpUnit { namespace CodingEvidence { class SummaryReadback; } }   // FP3: defined in CodingEvidenceSummaryReadback.h (D3D11), included by the .cpp only

namespace VpLaneProducts
{
	constexpr size_t kP11TensorTerm = 1;       // re_s1 = (jxx, jyy, jxy, lap_e)
	constexpr size_t kP11BandEnergyTerm = 2;   // re_s2 = (e1, e2, e3, off_lap)
	constexpr size_t kP11CoverageTerm = 4;     // re_s4 = (in_pic, off_share, vis, N)
	struct P11BandTextures { pl_tex s2 = nullptr; pl_tex s4 = nullptr; bool hasBands = false; };
	P11BandTextures ExtractP11BandTextures(const VpSkeleton::AcquireResult& res);
	// Test-only seam for synthetic P11 memo rigs that bypass RegionStatsKernel::Step (keeps LN-2 fail-closed in production).
	void RecordP11SlotBandsForTest(const void* s2, bool hasBands);
	void ForgetP11SlotBandsForTest(const void* s2);

	class RegionStatsKernel : public IProductKernel
	{
	public:
		RegionStatsKernel();   // out of line: m_summary holds an incomplete SummaryReadback here
		~RegionStatsKernel() override;
		VpSkeleton::ProductId Product() const override { return VpSkeleton::kP11RegionBlockStats; }
		// 6 absolute rgba32f terms at shift 4 (bw x bh): the declaration's 96 B per cell (ProductTexLayout::MatchesDecl).
		VpSkeleton::ProductTexLayout Layout(VpSkeleton::Dims dims) const override;
		uint32_t Steps(VpSkeleton::Dims dims) const override { return StepsFor(Product(), dims); }
		bool NeedsTap() const override { return true; }
		void SetStaticTextures(IStaticTextures* store) override { m_store = store; }
		bool Prepare(pl_gpu gpu, pl_dispatch dispatch, VpSkeleton::Dims dims) override;
		bool WarmUp(pl_gpu gpu, pl_dispatch dispatch, VpSkeleton::Dims dims,
			const WarmUpScratch& scratch, std::string& error) override;
		bool Step(KernelContext& c, uint32_t step) override;
		void OnSlotBlitted(size_t term, const void* oldTex, const void* newTex) override;
		void OnTextureReleased(const void* oldTex) override;
		void Release(pl_gpu gpu) override;
		void Abandon() override;
		std::string LastError() const override { return m_error; }
		uint64_t PrivateBytes(VpSkeleton::Dims dims, bool laneForm) const override;
		uint64_t ActualPrivateBytes(VpSkeleton::Dims dims) const override;
		std::vector<FallbackCatalog::Decision> Fallbacks() const override;
		// CE-1: false = a P11-only pass (u0..u5 unchanged), no P16 slot, nothing published; the pool is released at once.
		void SetOptionalOutputDemand(bool wanted) override;
		bool OptionalOutputWanted() const override { return m_p16Demand; }
		// FP3: also read the fused P16 grids back and reduce them to the per-frame CPU summary (SummaryRegistry); only while the P16 pass runs.
		void SetSummaryDemand(bool wanted) override;
		bool SummaryWanted() const override { return m_summaryDemand; }
		// The summary readback (null when not demanded / not yet prepared): counters for the status and the tests.
		const VpUnit::CodingEvidence::SummaryReadback* Summary() const { return m_summary.get(); }
		std::string StatusNote() const override;
		bool P16Wanted() const { return m_p16Demand; }

		// G4 / P-09: bind renderer host key so fused P16 outputs publish to CodingEvidence::GpuRegistry
		// and canonical G8 sourceBits are read from SourcePlanes::Find(host, seq).
		void BindHost(const void* host) { m_host = host; }
		void SetSourceBits(int bits) { m_sourceBits = (bits >= 8 && bits <= 12) ? bits : 10; }
		int SourceBits() const { return m_sourceBits; }
		// H-01 / Rule 4: visible fallback counters when neither KernelContext nor SourcePlanes supplied canonical sourceBits.
		uint64_t SourceBitsFallbacks() const { return m_sourceBitsFallbacks; }
		bool SourceBitsDefaulted() const { return m_sourceBitsDefaulted; }
		// The most recent fused P16 output produced by Step (u6 re_p16_block, u7 re_p16_period).
		bool LastP16Output(VpUnit::CodingEvidence::GpuBlockOutput* out) const;

		// The display facts the stats pass reads (transfer 0 = SDR gamma, 1 = PQ, 2 = HLG; the shader's re_transfer).
		// Until the light level unit supplies them through the hub they are the shown defaults.
		void SetDisplayFacts(int transfer, double sdrWhiteNits, const RegionEvidence::VisibilityParams& vis);

		// The last Step: whether P10's bands were bound (false = re_have_split 0) and why not.
		bool BandsUsed() const { return !m_noBands; }
		const std::string& BandsWhy() const { return m_bandsWhy; }
		bool DisplayFactsAreDefaults() const { return m_defaultFacts; }

		// The pure P11 pass GLSL (header and body) and its pinned FNV-1a 64 fingerprint.
		static std::string HeaderGlsl();
		static std::string BodyGlsl();
		static uint64_t PassFingerprint();

		// G4 / P-09 fused P11+P16 pass GLSL (8 UAVs: u0..u5 P11 bit-identical + u6..u7 P16) and its fingerprint.
		static std::string FusedHeaderGlsl();
		static std::string FusedBodyGlsl();
		static uint64_t FusedPassFingerprint();

		// Workgroup-LDS cropped & overlay-masked 1024-bin histogram + smooth-step / 4x4 MSB-LSB forensic GLSL (<= 14 CBVs, 1 UAV).
		static std::string ForensicAccumHeaderGlsl();
		static std::string ForensicAccumBodyGlsl();
		static std::string ForensicReduceBodyGlsl();

	private:
		struct P16Pool;
		bool Fail(KernelContext& c, const std::string& why);
		bool EnsureDummy(pl_gpu gpu);
		bool AcquireP16Slot(pl_gpu gpu, uint64_t seq, int gw, int gh, bool hostReadable, bool withForensic,
			pl_tex& outBlock, pl_tex& outPeriod, pl_tex& outForensic, pl_tex& outForensicPartial,
			std::shared_ptr<void>& outKeepAlive);
		void DrainRetiredPools(pl_gpu gpu);
		void ReleaseP16(pl_gpu gpu);
		void ClearRecordedSlots();

		pl_tex m_dummy = nullptr;           // the bands stand-in when P10 has none (1 x 1, never read); owned by the texture store
		IStaticTextures* m_store = nullptr;
		const void* m_host = nullptr;       // renderer host key for P16 publication and G8 sourceBits lookup
		std::shared_ptr<P16Pool> m_p16Pool; // ring of fused P16 u6/u7 rgba32f texture pairs (owned via GpuTexBackend)
		std::vector<std::shared_ptr<P16Pool>> m_retiredPools;   // H-02: live retiring pools kept until external keepAlive pins drop
		VpUnit::CodingEvidence::GpuBlockOutput m_lastP16;
		VpSkeleton::Dims m_p16AllocDims;
		uint64_t m_p16AllocBytes = 0;
		std::vector<const void*> m_recordedS2;   // P11 re_s2 slot handles tracked in the bands-validity registry
		std::string m_header, m_body;
		bool m_p16Demand = true;   // CE-1: a consumer reads the fused P16 output (true until the dispatcher says otherwise)
		bool m_summaryDemand = false;   // FP3: a P15 / P15c node wants the per-frame CPU summary of the P16 grids
		std::unique_ptr<VpUnit::CodingEvidence::SummaryReadback> m_summary;   // render thread; created at the first demanded Step
		std::string m_error;
		std::string m_bandsWhy;
		bool m_noBands = false;
		bool m_defaultFacts = true;
		bool m_sourceBitsDefaulted = false;
		uint64_t m_sourceBitsFallbacks = 0;
		int m_transfer = 0;
		int m_sourceBits = 10;
		double m_sdrWhite = 100.0;
		RegionEvidence::VisibilityParams m_vis;
	};
}
