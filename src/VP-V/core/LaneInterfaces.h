// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "P1SourceInterface.h"
#include "ProductSlots.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

// Skeleton S3-S7 contracts between the analysis lane (LaneRunner.h), the render thread's idle-gap
// scheduler (GapScheduler.h), the product producers (modules/input/source_analysis/lane/) and the host
// hooks the renderer implements later through the M2 hook layer (AnalysisLane.h lists them). Pure
// C++14: the host owns every device call; these interfaces only describe them.
namespace VpSkeleton {

// A source frame as the host hands it to the lane (capture/conversion thread). Luma samples are
// 16-bit; a sample scaled to the full 16-bit range is (raw << msbShift) (P010/P016: msbShift 0).
// LIFETIME: the planes stay valid while ANY copy of the view that holds `keepAlive` exists. The deleter
// of keepAlive runs on whichever thread drops the last copy (capture, render or a lane worker): it must
// be thread-safe and must not assume a lane lock is free (the lane never runs it under its own locks).
// The host
// sets keepAlive to an owner of the planes (a shared_ptr whose deleter returns them to the pool); the
// lane copies the view (and so the owner) for the whole of a job, so a ring overwrite or the host's
// OnFrameDropped / OnFrameRetired never frees planes under a running job. A view without keepAlive
// (tests, host-owned planes) is only valid until the host retires/drops the frame. The render-side
// mirror (LaneSourceRing::TryGet) carries no keepAlive: it is used at render start of a frame the
// render itself holds.
// The ONE MSB-align law (doc 91 D5): one raw luma sample scaled to the full 16-bit range, (raw << msbShift).
inline uint16_t MsbAlignSample(uint16_t raw, uint8_t msbShift) noexcept { return uint16_t(uint32_t(raw) << msbShift); }

struct SourceFrameView {
    uint64_t seq = 0;
    std::shared_ptr<const void> keepAlive;
    const uint16_t* luma = nullptr;
    uint32_t width = 0, height = 0, strideSamples = 0;   // samples per row (>= width)
    uint8_t msbShift = 0, sourceBits = 0;   // G8 sourceBits: 8 / 10 / 12; 0 = unspecified
    bool Valid() const { return luma != nullptr && width > 0 && height > 0 && strideSamples >= width; }
    // The ONE MSB-align law (doc 91 D5): one raw luma sample scaled to the full 16-bit range, (raw << msbShift).
    uint16_t MsbAlign(uint16_t raw) const { return MsbAlignSample(raw, msbShift); }
    // Row y, samples [x0, x0 + n), MSB-aligned into dst (n samples). The caller guarantees Valid() and the range.
    void Row16(uint32_t y, uint32_t x0, uint32_t n, uint16_t* dst) const {
        const uint16_t* src = luma + size_t(y) * strideSamples + x0;
        for (uint32_t i = 0; i < n; ++i) dst[i] = MsbAlign(src[i]);
    }
};

enum class ChunkResult : uint8_t { More, Done, Failed };

// One lane job: product `node->id` for frame `seq`, writing ring slot `ringSlot`.
struct LaneJobContext {
    const Node* node = nullptr;
    uint64_t seq = 0;
    LaneTicket ticket;
    int ringSlot = -1;
    const LaneInputs* inputs = nullptr;                 // pinned, positional (= node->inputs)
    std::array<const uint8_t*, kMaxInputs> inputData{}; // CPU products: input k's bytes (ring or live buffer); else null
    const SourceFrameView* source = nullptr;            // when the product reads the source frame
    uint8_t* out = nullptr;                             // CPU products: the ring slot's bytes; else null
    size_t outBytes = 0;
    Header* header = nullptr;                           // the lane header: a producer may set costUs only
    // Ordered chain (ProductDecl::orderedChain): the self lag input is absent (chain start or a predecessor that
    // never published): run in the declared reduced form (carry-forward). inputData / inputs->sets for that input
    // are null. False for every other product.
    bool chainReduced = false;
};

// A lane producer for one product. All calls for one product come from ONE thread (the lane side of
// its SlotSet): the OFA worker, the CPU worker, or the render thread for GPU-compute products.
// Budget passed by the render-thread takeover (LaneRunner::TakeOverCpuInFlight): the producer must finish without external waits.
constexpr uint32_t kTakeoverBudgetUs = ~uint32_t(0);

class ILaneProducer {
public:
    virtual ~ILaneProducer() {}
    virtual ProductId Product() const = 0;
    // Optional pre-claim deferral check (before Claim / StartWriting): true = transient wait
    // (e.g. P12 waiting for P12(N-1) to seal), so the runner returns WaitingInputs without
    // claiming/abandoning the slot or advancing nextSeq.
    virtual bool DeferBegin(uint64_t seq) const { (void)seq; return false; }
    // Once per job, after the claim, Writable and the input pins. False: cannot run this frame (the
    // runner abandons the job and counts it). Begin may follow an UNFINISHED job of the same producer
    // (a graph swap hands the producer to the next graph's runner, and the old runner's job is simply
    // left): Begin must reset ALL job state. Device work of such an abandoned job lands in the old
    // graph's buffers, which the host keeps until the old LaneState is released.
    virtual bool Begin(const LaneJobContext& job) = 0;
    // Called with kTakeoverBudgetUs (render-thread takeover), a producer must finish (Done or Failed) without waiting on any
    // external event; More is allowed only for its own remaining CPU work that strictly shrinks.
    // One bounded chunk of about budgetUs. Deterministic: the finished result never depends on how
    // the work was chunked.
    virtual ChunkResult RunChunk(const LaneJobContext& job, uint32_t budgetUs) = 0;
    // Predicted cost in microseconds of the NEXT chunk (0 = unknown). Producers whose cost is not the
    // CPU time of RunChunk (GPU-compute jobs: the CPU only records) override it so the gap scheduler
    // does not flood the device queue in a small gap.
    virtual uint32_t PredictChunkUs() const { return 0; }
    // Producer-device fence: the value signalled after this job's last write, and the polled completed
    // value. CPU and render-device products: 0 and UINT64_MAX.
    virtual uint64_t ProducerSignal() const { return 0; }
    virtual uint64_t ProducerCompleted() const { return ~uint64_t(0); }
    // The seal took the frame between chunks: stop submitting (device work already submitted lands;
    // the runner polls the fence before returning the buffer).
    virtual void Cancel(const LaneJobContext& job) { (void)job; }
};

// Work that shares the render thread's idle gap, in fixed class priority (design B6).
enum class GapClass : uint8_t { RenderAheadExtra = 0, EarlyUploadWrap = 1, LaneCompute = 2 };

class IGapWork {
public:
    virtual ~IGapWork() {}
    virtual GapClass Class() const = 0;
    virtual uint16_t Id() const = 0;                   // stable: deterministic order and traces
    virtual Tier WorkTier() const { return Tier::T0; }
    virtual double HeavyMs() const { return 0.0; }     // whole-job estimate: heavier first within a tier
    virtual bool HasWork() const = 0;
    virtual uint32_t PredictUs() const = 0;            // the next chunk's predicted cost
    virtual void RunChunk(uint32_t budgetUs) = 0;      // render thread, one chunk
    // The scheduler skipped this work because its prediction exceeds the chunk CAP (once per gap): a
    // measured cost above the cap would starve the work for good, so the work decays any cost it
    // remembers toward its own current prediction here. Render thread. Default: nothing remembered.
    virtual void OnCapNoFit() {}
};

// Render-device work of GPU-compute products (host hook, render thread only). Lane GPU-compute jobs
// run on the render device in the idle gap, so the seal and the dispatch are ordered on one thread:
// no fences (design B4).
class IGpuDispatcher {
public:
    virtual ~IGpuDispatcher() {}
    // Whether this dispatcher owns a GPU compute kernel for `product`. Default true for test doubles;
    // production SkeletonGpuDispatcher overrides this so owner-fill GPU products (e.g. kFocusMap,
    // kEdgeMap, kCodingEvidence) without a dispatcher kernel are not queued for DispatchLive.
    virtual bool SupportsProduct(ProductId) const { return true; }
    // Record chunk `chunk` of `chunkCount` of job.node->id for frame job.seq into ring slot
    // job.ringSlot. False: failed (the job is abandoned, counted and shown).
    virtual bool Dispatch(const LaneJobContext& job, uint32_t chunk, uint32_t chunkCount) = 0;
    // The in-render (live) form: the same shader, parameters and inputs, whole product at once.
    virtual bool DispatchLive(const Node& node, uint64_t seq, int liveIndex, const Header& hdr,
                              uint32_t missingInputs) = 0;
    // Deferred GPU takeover (render thread, GPU-legal Entrance phase): true when this dispatcher
    // implements BlitRingToLive so a partially-run chunked GPU lane job can finish its remaining
    // chunks in-place and blit Ring(ringSlot) -> Live(liveIndex) instead of restarting from chunk 0.
    virtual bool SupportsBlitRingToLive() const { return false; }
    virtual bool BlitRingToLive(ProductId /*product*/, int /*ringSlot*/, int /*liveIndex*/) { return false; }
    // Render thread notification when a chunked GPU lane job for (product, seq) is cancelled so
    // any per-frame tap pin held across chunks is released cleanly.
    virtual void OnJobCancelled(ProductId /*product*/, uint64_t /*seq*/) {}
};

// Asynchronous readback of a GPU product into system memory (host hook, render thread only): copy
// into a staging buffer, then poll QueryDone (non-blocking; D3D11 production implementation in
// drive/led_measure/NativeCopyReadback.h over NativeReadback.h). Never a blocking Map on the render context.
class IReadbackDevice {
public:
    virtual ~IReadbackDevice() {}
    virtual bool CopyToStaging(ProductId product, uint64_t seq, int stagingIndex) = 0;
    virtual bool QueryDone(int stagingIndex) = 0;                // non-blocking
    virtual bool QueryFailed(int /*stagingIndex*/) const { return false; }   // non-blocking async copy failure check
    virtual void Discard(int /*stagingIndex*/) {}                            // drop internal mapping of discarded slot
    virtual const void* MapNoWait(int stagingIndex, size_t* bytes) = 0;  // null when busy (DO_NOT_WAIT)
    virtual void Unmap(int stagingIndex) = 0;
};

} // namespace VpSkeleton
