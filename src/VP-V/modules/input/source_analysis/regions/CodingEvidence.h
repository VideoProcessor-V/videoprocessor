// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// input.source_analysis/regions: P16 kCodingEvidence, the CODING EVIDENCE of the source picture (the one measure of block
// coding, banding and effective bit depth; lead8/iface-P16.md). MOVED here from SourceResolutionDetector (U13: one owner, no
// private copy): the per-tile measure (MeasureTile: code histogram, 8/16 px period blocking, the 8x8 band-edge blocks, the robust
// grid / band readings), the grid finder (GridBlockiness), BandEdgeBlock, EffectiveBitsOf and the frame reduction (ReduceFrame).
//
// Product form: CPU, the default variant, per monitor frame seq. Bytes = Header + one record per tile (Serialise / Deserialise).
// The owner fill (MakeOwnerFill) measures the tile pack the monitor staged for that seq (Hub::Stage); consumers get it through
// SkeletonMemo::Acquire (Hub::AcquireTiles): no private measurement. Not acquired (no skeleton memo / declined) = coding evidence
// UNAVAILABLE, shown in the consumer's fallbacks. The one fallback (rules 1/5, rule 25 addendum): when NO renderer store exists at all
// (a standalone monitor: tests, tools; or a renderer torn down while jobs are still queued) the consumer calls this unit's
// Hub::MeasureWithoutMemo - the same MeasurePack the owner fill runs, counted here and shown by the consumer. Never measured privately.
//
// C++14, no Windows or libplacebo headers.
#pragma once

#include <atomic>
#include <cstddef>
#include <cmath>
#include <cstdint>
#include <functional>
#include <deque>
#include <map>
#include <utility>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include <VP-V/core/SkeletonAcquire.h>

namespace VpUnit
{
namespace CodingEvidence
{
	constexpr uint32_t kUnitVersion = 1;   // the core's kExpectedCodingEvidenceUnit
	constexpr const char* kUnitPath = "input/source_analysis/regions";

	// One tile's coding measure (spec 1b / 2d; hunt 2 M2/M3).
	// histogram: the code histogram; blockiness: boundary step against the others at the 8 / 16 px periods (1 = none);
	// gradient: the mean step; blocks / bandEdges / flatBlocks: the 8x8 blocks, those holding a band edge, flat ones.
	// flatHistogram: codes of the low-activity 8x8 blocks only; blockinessRobust: the grid found at any period 8 px .. tile / 8, any
	// phase, a boundary up to 3 px wide, both axes (the stronger; a staircase is no grid); blockPeriod: that period (0 = none);
	// bandEdgesRobust: 8x8 blocks with a band edge of two dominant levels.
	struct TileMeasure
	{
		std::vector<unsigned> histogram;
		double blockiness = 1.0, gradient = 0.0;
		int blocks = 0, bandEdges = 0, flatBlocks = 0;
		std::vector<unsigned> flatHistogram;
		double blockinessRobust = 1.0, blockPeriod = 0.0;
		int bandEdgesRobust = 0;
	};

	// The frame's reading (spec 1b: 1 = clean .. 0 = badly blocked or banded; spec 2d: the bits the picture really uses, 0 = unknown).
	struct FrameCoding
	{
		double bitrateQuality = 1.0, effectiveBits = 0.0;
		double blockiness = 1.0, bandShare = 0.0;
	};

	// `luma` row-major, `stride` in elements, values 0..1; `n` x `n` pixels on the frame's 16 px grid; `codeMaximum` = 1023 for 10 bit.
	TileMeasure MeasureTile(const float* luma, int stride, int n, int codeMaximum);

	// The frame from its tiles. `eligible[i]` (the caller's judgement: 1 = tile i may count as grid evidence; an exactly periodic
	// tile's own repeat looks like a grid) applies with codingFixes; a short or empty vector means not eligible.
	FrameCoding ReduceFrame(const std::vector<const TileMeasure*>& tiles, const std::vector<char>& eligible, bool codingFixes);

	// Hunt 2 M2: the effective bits of a code histogram: 16-code windows with at least 256 pixels whose neighbouring windows hold within
	// 3x as many, each window's occupancy as a Hill number of order 4; the median window. 0 when no window can be judged.
	double EffectiveBitsOf(const std::vector<unsigned long long>& histogram);
	// Hunt 2 M3: the coding-grid blockiness of one axis's mean absolute step per position (`steps[x]` between x and x + 1). 1 when no
	// grid stands out; `period` gets the grid's period in pixels (0 = none). `axisScale` is native codes per 10-bit axis code (1 at
	// <= 10-bit, 4 at 12-bit; clamped to >= 1) so the quarter-axis-code noise floor matches MeasureTile at all bit depths.
	double GridBlockiness(const std::vector<double>& steps, double& period, int axisScale = 1);
	// Hunt 2 M3: an 8x8 block (row-major codes) holds a band edge (two dominant levels a minimum to maximum step apart, split along a line).
	bool BandEdgeBlock(const int* block, int minimumStep, int maximumStep);

	// ---- the product's bytes ----
	std::vector<uint8_t> Serialise(const std::vector<TileMeasure>& tiles, int tileSize, int codeMaximum);
	bool Deserialise(const uint8_t* bytes, size_t size, std::vector<TileMeasure>& tiles);

	// ---- the fill's input and the consumer's access ----
	// The tiles of one monitor frame as the monitor quantised them (tile-major, tileSize^2 floats each, values 0..1).
	struct TilePack
	{
		int tiles = 0, tileSize = 0, codeMaximum = 1023;
		std::vector<float> luma;
	};

	// The one per-pack measure (MeasureTile per tile, tile order): what the owner fill serialises and what the no-store fallback
	// returns. False (nothing measured) when the pack is malformed; zero tiles = true with no records (the fill declines that case).
	bool MeasurePack(const TilePack& pack, std::vector<TileMeasure>& tiles);

	// Process-wide seam (module-level; no Bill file): the skeleton module gives the memo provider, the monitor stages its pack and
	// Acquires. A later MemoFor of the core replaces the provider only.
	// Lifetime: Instance() is never destroyed (a leaked heap object), so a module destructor running during static destruction
	// still finds it. The provider is called under a shared lock that SetMemoProvider / ClearMemoProvider take exclusively: once a
	// clear returns, no call into the old provider (and the module its lambda captured) is running or can start.
	class Hub
	{
	public:
		using MemoProvider = std::function<std::shared_ptr<VpSkeleton::SkeletonMemo>(const void* host)>;
		static Hub& Instance();
		// Installs `provider` (nullptr = none) and returns its token (0 for nullptr). Waits for in-flight provider calls.
		uint64_t SetMemoProvider(MemoProvider provider);
		// Clears the provider only if `token` is still the installed one (a newer module's provider is kept). Waits as above.
		void ClearMemoProvider(uint64_t token);
		// The visible no-store fallback (no renderer store exists): MeasurePack, counted (MeasuredWithoutMemo). The CALLER shows it.
		bool MeasureWithoutMemo(const TilePack& pack, std::vector<TileMeasure>& tiles);
		unsigned long long MeasuredWithoutMemo() const { return withoutMemo_.load(std::memory_order_relaxed); }
		// Stage the pack for `(memoKey, seq)` (or unscoped `seq` with `memoKey == nullptr`); the fill takes it.
		void Stage(const VpSkeleton::SkeletonMemo* memoKey, uint64_t seq, std::shared_ptr<const TilePack> pack);
		std::shared_ptr<const TilePack> Staged(const VpSkeleton::SkeletonMemo* memoKey, uint64_t seq) const;
		void Unstage(const VpSkeleton::SkeletonMemo* memoKey, uint64_t seq);
		void Stage(uint64_t seq, std::shared_ptr<const TilePack> pack) { Stage(nullptr, seq, std::move(pack)); }
		std::shared_ptr<const TilePack> Staged(uint64_t seq) const { return Staged(nullptr, seq); }
		void Unstage(uint64_t seq) { Unstage(nullptr, seq); }
		// Stage + Acquire + Deserialise + Unstage. False (with `why` = the Acquire token or "no skeleton memo") = unavailable.
		bool AcquireTiles(const void* host, uint64_t seq, std::shared_ptr<const TilePack> pack, std::vector<TileMeasure>& tiles, std::string& why);
		size_t StagedOrderSizeForTesting() const
		{
			std::lock_guard<std::mutex> g(mutex_);
			return stagedOrder_.size();
		}
	private:
		using StagedKey = std::pair<const VpSkeleton::SkeletonMemo*, uint64_t>;
		mutable std::mutex mutex_;   // staged_
		std::shared_timed_mutex providerMutex_;   // provider_ + providerToken_; shared while the provider is called
		MemoProvider provider_;
		uint64_t providerToken_ = 0, nextToken_ = 0;
		std::atomic<unsigned long long> withoutMemo_{ 0 };
		std::map<StagedKey, std::shared_ptr<const TilePack>> staged_;
		std::deque<StagedKey> stagedOrder_;
	};

	// The owner fill of (kCodingEvidence, Cpu): measures Hub::Staged(request.seq). keepFrames = how many frames after its own the
	// product stays readable: the asking monitor's worker lags the renderer by up to its latency, so the registrar passes
	// SourceResolutionMonitor::kLatencyFrames (derived from the monitor's job-queue depth, not a fixed number). A frame older than
	// the window is released and read as visible unavailability (FrameReleased).
	VpSkeleton::OwnerFill MakeOwnerFill(Hub& hub, uint8_t keepFrames);

	// ---- G4 / P-09 fused GPU P11+P16 coding evidence (zero libplacebo headers here; opaque handles) ----
	// Grid reconciliation (Products.h:1329 shift 3 / 8 B vs QualityPatternRecord.h:85-89 cellEdge 16 / 2x4ch):
	//   - AddTerm(kCodingEvidence, 3, 8) = 8 B / 64 px = 0.125 B/px.
	//   - Fused inside RegionStatsKernel::Step using strictly 2 extra UAVs (u6 = re_p16_block, u7 = re_p16_period, rgba32f = 32 B/cell,
	//     hitting D3D11 FL 11.0 cs_5_0's 8-UAV hardware ceiling alongside P11's u0..u5).
	//   - One texel per RegionStatsKernel block B = RegionEvidence::BlockSizeFor(height) in {8, 16, 32, 64} (zero write race at any size):
	//     at 1080p (B = 16 = QualityPattern::kBlockGridCellEdge) 32 B / 256 px == 0.125 B/px exact match; at 4K (B = 32) 0.03125 B/px.
	struct BitDepthLaw
	{
		int sourceBits = 10;
		int codeMax = 1023;
		int axisScale = 1;
		int minBandStep = 2;
		int maxBandStep = 8;
		float scaleFromQ6 = 1.0f;
	};
	// Single shared bit-depth law (G8 canonical sourceBits: 8 / 10 / 12; never assumes 10-bit).
	BitDepthLaw BitDepthConfig(int sourceBits);

	// Opaque handle pair published by RegionStatsKernel::Step for (host, seq) on its single fused P11+P16 compute pass.
	// u6 (`blockTex`):  rgba32f (sum_all, sum_b16, bandEdges*256 + flatBlocks, hash24)
	// u7 (`periodTex`): rgba32f (sum_b8, sum_b12, sum_b24, sum_b48)
	// Forensic bit-depth summary packed alongside P16 into a 262 x 1 Rgba32F texture (4192 B = 4 KB hist + 96 B lattice):
	//   words [0..1023]:    cropped, overlay-masked 1024-bin 10-bit-axis code histogram (4096 B)
	//   words [1024..1031]: zero-curvature smooth-patch 1st-difference counts d1 in [1..8] (32 B)
	//   words [1032..1047]: 4x4 non-rail MSB-quadrant vs LSB contingency counts C[q][r] (64 B)
	constexpr size_t kForensicHistBins = 1024u;
	constexpr size_t kForensicD1Bins = 8u;
	constexpr size_t kForensicMsbLsbCells = 16u;
	constexpr size_t kForensicTotalWords = kForensicHistBins + kForensicD1Bins + kForensicMsbLsbCells; // 1048
	constexpr int kForensicTexWidth = static_cast<int>(kForensicTotalWords / 4u);                       // 262
	constexpr int kForensicPartialGroups = 64;

	struct GpuBlockOutput
	{
		void* blockTex = nullptr;
		void* periodTex = nullptr;
		void* forensicTex = nullptr;
		uint64_t seq = 0, epoch = 0;   // H-02: memo/queue epoch (invalidates cross-discontinuity stale reads)
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t gridW = 0;
		uint32_t gridH = 0;
		int blockSize = 16;
		int sourceBits = 10;
		int rectLeft = 0;
		int rectTop = 0;
		int rectRight = 0;
		int rectBottom = 0;
		std::shared_ptr<void> keepAlive;
	};

	// Deterministic frame summary reduced from the fused GPU P16 block grids (u6, u7).
	struct GpuFrameSummary
	{
		double blockiness8 = 1.0;
		double blockiness12 = 1.0;
		double blockiness16 = 1.0;
		double blockiness24 = 1.0;
		double blockiness48 = 1.0;
		double blockiness = 1.0;        // max(blockiness8, blockiness16), matching MeasureTile::blockiness
		double dominantPeriod = 0.0;    // argmax period in {8, 12, 16, 24, 48}, 0 when unblocked
		int bandEdges = 0;              // 8x8 two-level band-edge blocks matching MeasureTile::bandEdges
		int flatBlocks = 0;             // 8x8 flat blocks matching MeasureTile::flatBlocks
		int totalSubBlocks = 0;
		uint32_t frameHash32 = 0;       // deterministic FNV-1a 32-bit reduction of block hash24 values (O(1) copy-flag check)
		bool hasForensics = false;
		uint32_t hist10[kForensicHistBins] = {};
		uint32_t smoothD1Counts[kForensicD1Bins] = {};
		uint32_t msbLsbTable[4][4] = {};

		static bool ExactCopyOf(uint32_t a, uint32_t b);
	};

	// The summary's blockiness with a non-finite value read as neutral (1 = no coding grid): the one fail-closed read of the field.
	inline double BlockinessOrNeutral(const GpuFrameSummary& s) { return std::isfinite(s.blockiness) ? s.blockiness : 1.0; }

	// Deterministic row-major CPU reduction of the fused P16 u6/u7 rgba32f textures.
	GpuFrameSummary ReduceGpuBlocks(const float* blockRgba32f, const float* periodRgba32f,
		int gridW, int gridH, int width, int height, int blockSize,
		int rectLeft, int rectTop, int rectRight, int rectBottom, int sourceBits);

	// Deterministic CPU reference mirror of the fused GPU P16 block outputs (MSB-aligned R16 luma values, Q6 lane scale).
	void ComputeGpuBlockReference(const uint16_t* lumaMsbAligned, int stride, int width, int height, int blockSize,
		int rectLeft, int rectTop, int rectRight, int rectBottom, int sourceBits,
		std::vector<float>& outBlockRgba32f, std::vector<float>& outPeriodRgba32f);

	// Unpacks and bounds-checks the 262 x 1 Rgba32F (4192 B) GPU forensic summary into `inoutSummary`.
	bool UnpackGpuForensics(const float* forensicRgba32f, size_t floatCount, uint64_t maxPixels,
		GpuFrameSummary& inoutSummary);

	// Deterministic CPU reference mirror of the cropped, overlay-masked GPU workgroup-LDS forensic pass.
	void ComputeGpuForensicReference(const uint16_t* lumaMsbAligned, int stride, int width, int height, int blockSize,
		int rectLeft, int rectTop, int rectRight, int rectBottom,
		const float* auxS5Rgba32f, int gridW, int gridH,
		std::vector<float>& outForensicRgba32f);

	// Process-wide registry linking RegionStatsKernel::Step's fused P16 publication to (kCodingEvidence, AcquireForm::Gpu).
	class GpuRegistry
	{
	public:
		static GpuRegistry& Instance();
		void Publish(const void* host, const GpuBlockOutput& output);
		bool Find(const void* host, uint64_t seq, uint64_t epoch, GpuBlockOutput* out) const;
		void Erase(const void* host, uint64_t seq);
		void ClearHost(const void* host);
	private:
		mutable std::mutex mutex_;
		std::map<const void*, std::vector<GpuBlockOutput>> hosts_;
	};

	// ---- FP3: the per-frame CPU summary of the fused P16 grids (ONE computation, ReduceGpuBlocks) ----
	// The render thread reads the two P16 textures of a frame back without waiting (CodingEvidenceSummaryReadback.h, the shared
	// LaneReadback.h ReadbackRing), reduces them with ReduceGpuBlocks and publishes the result here; the P15 / P15c lane producer
	// (identity/quality_pattern/QualityPatternProducer.h) and any later CPU reader read it. Nothing else reduces the grids.
	// An entry is either a summary or a visible MISSING mark (the readback failed, found no staging slot or fell too far behind).
	struct SummaryEntry
	{
		uint64_t seq = 0, epoch = 0;
		GpuFrameSummary summary;
		int sourceBits = 10;
		bool missing = false;   // true: no summary exists for this (seq, epoch); `summary` is not valid
	};

	// Process-wide, keyed (host, seq, epoch), bounded per host like GpuRegistry (one entry per seq; a newer publication of the same seq
	// replaces the older). Cleared by GpuRegistry::ClearHost (every place that drops the host's P16 outputs drops its summaries too).
	class SummaryRegistry
	{
	public:
		// Entries kept per host: the P16 ring window (history 2 + current + the ahead ceiling), one summary per frame of it.
		static size_t CapacityPerHost();
		static SummaryRegistry& Instance();
		void Publish(const void* host, const SummaryEntry& entry);
		// Records that no summary will exist for (seq, epoch) (counted, shown by the consumer as "coding evidence late").
		void MarkMissing(const void* host, uint64_t seq, uint64_t epoch, int sourceBits);
		// Exact (host, seq, epoch) lookup: false for an absent entry or another epoch.
		bool Find(const void* host, uint64_t seq, uint64_t epoch, SummaryEntry* out) const;
		// The entry of `seq` whatever its epoch (a lane reader does not know the memo epoch the summary was made under).
		bool FindSeq(const void* host, uint64_t seq, SummaryEntry* out) const;
		// The highest seq published or marked missing for the host; false when it has none.
		bool NewestSeq(const void* host, uint64_t* seq) const;
		// The readback behind the registry is configured and running for the host (set by the pump, cleared with the host).
		void SetActive(const void* host, bool active);
		bool Active(const void* host) const;
		// Demand flag raised when SourceResolutionMonitor wants GPU active-rect forensic summaries even without P15 in the graph.
		void SetForensicWanted(const void* host, bool wanted);
		bool ForensicWanted(const void* host) const;
		// Bumped by every ClearHost: a readback that started before a clear carries the old value and its result is dropped, so a summary
		// of a cleared era is never published into the next one.
		uint64_t Generation(const void* host) const;
		// Publish only while `generation` is still the host's current one; false (and nothing stored) when the host was cleared since.
		bool PublishIfCurrent(const void* host, uint64_t generation, const SummaryEntry& entry);
		size_t CountOf(const void* host) const;
		void ClearHost(const void* host);
		unsigned long long Published() const { return published_.load(std::memory_order_relaxed); }
		unsigned long long MissingMarked() const { return missing_.load(std::memory_order_relaxed); }
	private:
		void PublishLocked(const void* host, const SummaryEntry& entry);   // mutex_ held
		struct HostEntries
		{
			std::vector<SummaryEntry> entries;
			bool active = false;
			bool forensicWanted = false;
		};
		mutable std::mutex mutex_;
		std::map<const void*, HostEntries> hosts_;
		std::map<const void*, uint64_t> generations_;   // never erased (a few pointers); under mutex_
		std::atomic<unsigned long long> published_{ 0 };
		std::atomic<unsigned long long> missing_{ 0 };
	};

	// Extracts the published GpuBlockOutput from a (kCodingEvidence, AcquireForm::Gpu) AcquireResult (null otherwise).
	const GpuBlockOutput* GpuOutputOf(const VpSkeleton::AcquireResult& r);

	// The owner fill of (kCodingEvidence, Gpu): cross-publishes with kP11RegionBlockStats so GPU pass count == 1
	// regardless of whether P11 or P16 is acquired first (P-09). Zero extra VRAM (textures owned by RegionStatsKernel).
	VpSkeleton::OwnerFill MakeGpuOwnerFill();
}
}
