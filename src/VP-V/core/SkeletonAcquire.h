// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "ComputeOnce.h"
#include "FallbackCatalog.h"
#include "GpuAllocator.h"
#include "ProductCatalog.h"
#include "Products.h"
#include "QueueWindow.h"
#include "VariantKey.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

// B1 (refs/126 s1.2; owner rule 2026-11-12): GET-OR-COMPUTE-AND-PUBLISH, the one access path to a shared skeleton
// product. Owner: control/skeleton. Pure C++14 (bodies in core/SkeletonAcquire.cpp), no Windows, no GPU API (a GPU form is an
// opaque handle the owning unit's fill creates through the skeleton's GPU dispatcher). Contract: modules/control/skeleton/README.md "Acquire".
//
//   G1 every consumer ASKS: Acquire(id, seq, form, variant)
//   G2 the product exists for that frame (the lane's sealed / live-filled slot, or a memo an earlier reader caused) -> reused
//   G3 absent -> the ONE fill registered for (product, form) by the OWNING unit (the catalog's unit, ProductRows) computes it
//      once and PUBLISHES it into the per-frame memo spot under (id, seq, form, canonical variant); every later reader of
//      that frame reuses it. Concurrent readers of one key wait for the one fill (never a second computation).
//   G4 a variant ("my own split when the shared one does not fit") is never computed privately: the owner declares its
//      variant axes and publishes the variant under its key; an undeclared axis is refused, visibly.
//   G5 a fill that cannot run is AcquireStatus::Unavailable with a cause: counted per product and cause, on the status lines
//      and engaged as the Fallbacks entry "skeleton acquire <product token>" (Decisions(): the Ctrl+I / Config status /
//      Ctrl+Alt+D path), released when the product is served again. Never log-only.
//
// Lifetime: memo spots live for their frame. OnSeal(seq) releases every memo of frames older than seq - keepFrames
// (keepFrames 0 = discarded when the next frame seals: the owner's per-frame memo, owner-decisions 2026-11-12 17:31).
// QUEUE-KEYED (lead10/design-queue-keyed-products.md, owner 2026-11-14 08:33 EST): with a QueueWindow (SetWindow) a spot stays
// attached to ITS frame until the frame has left the queue (f < min(seal - back, presented - history)); a fill beyond
// current + ahead is NotQueued, beyond the planned ahead depth NotPlannedAhead (SetAheadPlan); a dropped frame is Discard()ed, a
// discontinuity Invalidate()s everything (owner Q1 a). Nothing attached to a queued frame is ever evicted to make room (owner Q2).
// A request for a released frame is refused (FrameReleased), never silently recomputed; "released" is per owner (a frame inside
// an owner's DeclaredHistory() window that nobody filled yet fills once at read). A result carries a PIN: the bytes /
// handle stay valid while the reader holds it, even past OnSeal. A GPU spot whose recorded read fence (NoteGpuRead) is not
// complete yet (SetFenceCompleted) is retired only when it completes: its keep-alive is not dropped under a GPU read.
// GPU bytes are budgeted against the VRAM ledger grant (SetGpuBudget; reserved BEFORE the fill); CPU bytes are counted.
//
// Threads: the memo is thread-safe and fills run outside its lock (NO lock is held across an owner fill, so a fill may
// Acquire its prerequisites: nested get-or-compute-and-publish, owner rule 2026-11-13). The re-entrancy guard is PER KEY
// and cycles are detected BY KEY: a fill asking (directly or through other fills, on this thread or across threads that
// wait for each other's fills) for a key whose fill is waiting on it is refused as Reentrant, never a deadlock. The per-key
// guard is per memo instance (a fill of memo A asking memo B for the same key is not a cycle). A fill must NOT hand a nested
// Acquire to another thread and wait for it (a pool worker is not in the wait graph: that deadlock would not be detected).
// L-CORE thread contract (lead8/iface-L-CORE.md s5, OD 11-14 04:26 (a)): the render thread is declared by the skeleton
// (SetRenderThread, every Begin). Until it is declared no thread is KNOWN to be the render thread: a GPU form and a
// render-thread-bound fill are Unavailable(WrongThread) on every thread (a lane worker's fill must never run off-thread by
// default); for the CPU lane reads below an undeclared render thread still counts every thread as the render thread. CPU forms are
// Acquire-able from ANY thread and pinned; a lane slot read is render-thread state, so off the render thread a lane CPU
// product is served from its PUBLISHED bytes (copied out through the lane lease, counted reusedLaneCopy, never recomputed);
// a GPU form and a render-thread-bound fill (OwnerFill::renderThreadOnly: the lane's CPU live computes) asked off the render
// thread are Unavailable(WrongThread), visible. The memo exists per renderer with or without the analysis lane (the skeleton
// module holds it); a lane BINDS it (BindLane) and unbinds by token (UnbindLane): the module registrations stay.
namespace VpSkeleton {

enum class AcquireForm : uint8_t { Cpu, Gpu };

inline const char* Token(AcquireForm f) { return f == AcquireForm::Cpu ? "cpu" : "gpu"; }

// VariantKey and the precision axis values: core/VariantKey.h (split out so core/QueueWindow.h can name a variant).

// A GPU form: an opaque resource of the skeleton's GPU dispatcher (texture / buffer / view), the fence value after which it
// is readable, and a keep-alive the memo holds until the frame is released AND its last recorded read fence completed.
// A lane GPU product's handle names the lane slot (textureSet + ring/live + index) of the dispatcher's product textures.
struct GpuMemoHandle {
    void* resource = nullptr;
    void* view = nullptr;
    const void* textureSet = nullptr;   // lane products: the dispatcher's texture set of the product
    int32_t index = -1;                 // lane products: ring slot or live buffer
    bool ringSlot = false;
    uint64_t fence = 0;                 // readable after this producer fence value
    uint64_t seq = 0;                   // source frame sequence of a lane GPU slot
    uint32_t format = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t bytes = 0;                 // budgeted against the ledger grant
    std::shared_ptr<void> keepAlive;
    bool Valid() const { return resource != nullptr || view != nullptr; }
};

// R2 (lead 12): THE sanctioned GPU context of a non-view GPU owner fill. A fill that makes something on the GPU (not a VIEW of another
// unit's texture) gets the render device, the dispatch and texture allocation ONLY through OwnerFillRequest::gpu, never by capturing
// a pl_gpu of its own. The device side (IOwnerGpuDevice) is the skeleton GPU dispatcher (SkeletonGpuDispatcher; libplacebo stays
// out of core: the handles are opaque here). Every texture the fill allocates is accounted against the fill's reserve
// (OwnerFill::reserveBytes, itself reserved against the VRAM ledger grant BEFORE the fill): an allocation beyond it is refused,
// counted (AcquireCounters::gpuAllocRefused) and worded (the fill's decline reason). The context is valid for the fill call only:
// it is closed when the fill returns (Gpu() / Dispatch() null, Allocate refused), so a kept pointer gets nothing.
class IOwnerGpuDevice {
public:
    virtual ~IOwnerGpuDevice() {}
    virtual void* OwnerGpu() const = 0;        // the render pl_gpu (opaque in core)
    virtual void* OwnerDispatch() const = 0;   // the dispatcher's pl_dispatch (opaque in core)
    // One sampleable + storable texture of `shape`: out.resource = the pl_tex, out.width / height / format / bytes (ShapeBytes) set,
    // out.keepAlive destroys it at the device's next GPU-legal phase (or forgets it when the device died). False: `why`.
    virtual bool CreateOwnerTexture(const TexShape& shape, GpuMemoHandle& out, std::string& why) = 0;
    // The device's compute shared memory per workgroup in bytes (libplacebo glsl.max_shmem_size), so a fill's kernels can check
    // their need without naming the device. 0 = not known: a fill that needs shared memory refuses visibly.
    virtual uint64_t OwnerMaxSharedMemory() const { return 0; }
};

class OwnerGpuContext {
public:
    OwnerGpuContext(IOwnerGpuDevice* device, uint64_t grantBytes) : device_(device), grant_(grantBytes) {}
    OwnerGpuContext(const OwnerGpuContext&) = delete;
    OwnerGpuContext& operator=(const OwnerGpuContext&) = delete;

    void* Gpu() const { return open_ && device_ != nullptr ? device_->OwnerGpu() : nullptr; }
    void* Dispatch() const { return open_ && device_ != nullptr ? device_->OwnerDispatch() : nullptr; }
    // The device's compute shared memory per workgroup (bytes); 0 when closed, with no device, or not known (IOwnerGpuDevice).
    uint64_t MaxSharedMemory() const { return open_ && device_ != nullptr ? device_->OwnerMaxSharedMemory() : 0u; }
    // A texture of `shape`, accounted against the grant. False (nothing allocated): closed, no device, over the grant or refused by
    // the device; `why` says which. Body out-of-line in core/SkeletonAcquire.cpp.
    bool Allocate(const TexShape& shape, GpuMemoHandle& out, std::string& why);
    uint64_t Granted() const { return grant_; }
    uint64_t Used() const { return used_; }
    uint64_t Made() const { return made_; }
    uint64_t Refused() const { return refused_; }
    bool OverGrant() const { return overGrant_; }
    const std::string& LastRefusal() const { return lastRefusal_; }
    void Close() { open_ = false; }

private:
    IOwnerGpuDevice* device_ = nullptr;
    uint64_t grant_ = 0;
    uint64_t used_ = 0;
    uint64_t made_ = 0;
    uint64_t refused_ = 0;
    std::string lastRefusal_;
    bool open_ = true;
    bool overGrant_ = false;
};

enum class AcquireStatus : uint8_t {
    Reused,         // G2: the lane's sealed / live-filled slot, or a memo published earlier for this frame
    FilledAtRead,   // G3: absent; the owner's fill ran now (once) and published it
    Unavailable     // G5: see the cause
};

enum class AcquireCause : uint8_t {
    None,
    NoOwnerFill,         // nobody owns a fill for (product, form)
    NoGpuDispatcher,     // a GPU form with no skeleton GPU dispatcher (the SkeletonModule no-dispatcher wiring)
    OwnerDeclined,       // the owner's fill returned false or threw (input missing, VRAM refused ...)
    RegulatorDropped,    // the regulator shed the product (optional fill)
    FrameReleased,       // the frame's memo was already released (lifetime = frame): never recomputed
    VariantUndeclared,   // the owner does not serve that variant axis (G4)
    OverBudget,          // the ledger grant cannot hold the result
    NoLedgerGrant,       // a GPU spot with no VRAM ledger grant for the memo (nothing may be allocated outside the ledger)
    LanePending,         // the lane's GPU live fill is recorded but not run yet (deferred to Entrance)
    LaneFailed,          // the lane's deferred GPU live fill failed
    NoGpuHandle,         // the lane holds the GPU product but its texture is not reachable (dispatcher not configured)
    Reentrant,           // an owner fill asked for its own key, directly or through a cycle of fills (would wait for itself)
    WrongThread,         // a GPU form, a render-thread-bound fill or a lane slot read asked off the render thread (L-CORE s5)
    NotQueued,           // the frame is beyond the queue window (seq > current + ahead): not a fill (design s2.3)
    NotPlannedAhead,     // the frame is beyond the product's planned ahead depth (SetAheadPlan; design s2.7): made at its render
    PresentsStalled,     // presents stopped advancing past the window (design s9.0 A3 / audit S3): ahead demand stops, nothing evicted
    ReadbackPending,     // async GPU -> CPU readback in flight (non-latched: retries on next Acquire; mirrors LanePending)
    CauseCount
};

inline const char* Token(AcquireStatus s)
{
    switch (s) {
    case AcquireStatus::Reused: return "reused";
    case AcquireStatus::FilledAtRead: return "filled at read";
    case AcquireStatus::Unavailable: return "unavailable";
    }
    return "?";
}

const char* Token(AcquireCause c);

enum class AcquireSource : uint8_t { None, LaneSlot, Memo };

struct AcquireResult {
    AcquireStatus status = AcquireStatus::Unavailable;
    AcquireCause cause = AcquireCause::None;
    AcquireSource source = AcquireSource::None;
    const uint8_t* cpu = nullptr;           // CPU form: valid while `pin` is held
    size_t cpuBytes = 0;
    GpuMemoHandle gpu;                      // GPU form (gpu.Valid())
    std::shared_ptr<const void> pin;        // the memo spot or the lane state: what keeps `cpu` / `gpu` alive
    bool Ok() const { return status != AcquireStatus::Unavailable; }
};

// What the owner's fill is asked for.
struct OwnerFillRequest {
    const void* host = nullptr;   // the renderer whose memo asks (SkeletonMemo::SetHost; null in a standalone memo)
    ProductId id = kNoProduct;
    uint64_t seq = 0;
    AcquireForm form = AcquireForm::Cpu;
    VariantKey variant;   // canonical
    // R2: the sanctioned GPU context, set ONLY for a non-view GPU fill (null for CPU and view fills). Valid during the call only.
    OwnerGpuContext* gpu = nullptr;
};
// What it produces: the CPU form (`bytes`) or the GPU form (`gpu`).
struct OwnerFillOutput {
    std::vector<uint8_t> bytes;
    GpuMemoHandle gpu;
    std::string declineReason;   // a declining fill's reason: shown with the cause (LastCause, Fallbacks entry)
    // Non-latched async readback pending (S#1 / R1): when the fill returns false with pending = true, Acquire reports
    // AcquireCause::ReadbackPending and does NOT latch Declined in memo_ so subsequent calls retry (mirrors LanePending).
    bool pending = false;
    // Non-latched lane-slot coordination miss: when an off-thread CPU fill loses a SlotSet Claim/StartWriting race
    // against LaneRunner or Seal, Acquire reports AcquireCause::LanePending without latching Declined in memo_.
    bool lanePending = false;
    // P1-08: transient decline (e.g. EarlyUpload Pending/Uploading) that still reports OwnerDeclined
    // without latching Entry::Declined in memo_ so later intra-frame slices can retry.
    bool retryableDecline = false;
    // Optional explicit AcquireCause propagated on decline (e.g. OverBudget / NoLedgerGrant / NotPlannedAhead /
    // LanePending / ReadbackPending from an inner Acquire call) so callers report the real cause instead of OwnerDeclined.
    AcquireCause declineCause = AcquireCause::None;
    // PER-RESULT lifetime (design s2.3): Frame = a one-render-frame VIEW (released at the next seal, e.g. P13 of the render
    // frame); Window = kept with its frame in the queue (an owned ahead texture); AheadUntilRender = kept ONLY while
    // seq >= lastSeal (until its own render seal passes, never extended behind by keepFrames_); FillDefault = OwnerFill::frameScoped.
    enum class Scope : uint8_t { FillDefault, Frame, Window, AheadUntilRender } scope = Scope::FillDefault;
};

// The owning unit's fill of ONE (product, form). `memo` lets a fill get-or-compute its inputs through the same path.
// False (or an exception) = declined (visible as OwnerDeclined).
class SkeletonMemo;
struct OwnerFill {
    std::function<bool(const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput&)> fill;
    uint32_t variantAxes = 0;    // the VariantKey axes this owner serves (0 = the default variant only)
    VariantKey defaults;         // the owner's own form (canonicalisation); defaults.stage must be 0 (the source planes)
    uint64_t reserveBytes = 0;   // GPU: bytes reserved against the ledger grant BEFORE the fill (a larger result re-checks)
    // Optional GPU bytes planned per AHEAD frame when ahead storage differs from the render frame (e.g. P10 ahead
    // splits are Compact, once each, whereas the render frame holds Full * fillsPerFrame). 0 = use reserve/measured bytes.
    uint64_t aheadReserveBytes = 0;
    // Optional: step this product's ahead depth down frame-by-frame (4, 3, 2, 1, 0) in AheadLadderStates instead of
    // shedding its entire ahead class at once (e.g. kP10dSingleSplitD kept single-split D band).
    bool stepDownFrameByFrame = false;
    // GPU, an owner that serves the size / scale axes: the reserve of the ASKED variant (canonical key), in place of reserveBytes
    // for that fill (reserved BEFORE it, and the grant of its OwnerGpuContext). Empty = reserveBytes for every variant. A pure
    // function of the key (it is called under the memo lock); reserveBytes stays the ahead planner's figure until a fill is measured.
    std::function<uint64_t(const VariantKey&)> reserveFor;
    // L-CORE (iface-L-CORE s5): the thread contract. A CPU fill runs on the asking thread (any thread) unless it touches render
    // state (renderThreadOnly: the lane's CPU live computes); a GPU fill is ALWAYS render thread.
    bool renderThreadOnly = false;
    // Frame-scoped: the spot is a VIEW valid for one render frame (P13 plane views): released at the NEXT OnSeal whatever
    // keepFrames is.
    bool frameScoped = false;
    // A GPU VIEW of something another unit owns (0 bytes, no texture made): needs neither the skeleton GPU dispatcher nor a
    // ledger grant (nothing is allocated). Its result must carry gpu.bytes == 0.
    bool view = false;
    // P-08 / G5 hybrid view-or-owned GPU fill (kP13SourceRing): allows 0-byte Scope::Frame views even without a GPU
    // dispatcher / ledger grant (MEMO-T9), while providing OwnerGpuContext when gpuPresent_ && gpuGranted_ and enforcing
    // gpuBytes_ + out.gpu.bytes <= gpuBudget_ for owned Scope::Window allocations.
    bool hybridViewOrOwned = false;
    // The fill publishes PIXEL values: a Float16 precision request is refused (VariantUndeclared; 12-bit rule).
    bool pixelData = false;
    // Frames its spots are KEPT after their own frame (max with SetKeepFrames): 1 = frame n-1 stays readable while n renders
    // (P1 GPU: the matcher's A is the previous frame's B, iface-L-B4). 0 = the owner's per-frame memo (OD 11-12 17:31).
    uint8_t keepFrames = 0;
    // Queue-keyed products (design s2.3): the DECLARED reader lag of this product's consumers (P1 GPU: 1 = frame n - 1 is read
    // while n renders). An input of the window's history term H (the skeleton folds it in); the memo keeps a spot at least this
    // many frames behind the release edge. keepFrames above is the same declaration under its B1 name (the larger one counts).
    uint8_t historyFrames = 0;
    uint8_t DeclaredHistory() const { return historyFrames > keepFrames ? historyFrames : keepFrames; }
    // The S3 admission link (design s2.7): the class of this product's ahead work (shed order) and the ahead depth its consumers
    // declared (a Core product keeps at least this much when memory is short).
    JobClass jobClass = JobClass::Core;
    uint16_t aheadDepth = 0;
    // GF-P1 (lead ruling; owner OD 2026-11-14: ahead cap 6): aheadDepth is stored CAPPED at kAheadCeiling (the ladder's Core floor
    // reads it); `aheadAsked` is the uncapped request when it was larger (0 = aheadDepth is the request) and `aheadBy` names the
    // requester (a static string; null = unnamed). Both only feed the window's existing ceiling notice (ActiveAheadDemands).
    uint16_t aheadAsked = 0;
    const char* aheadBy = nullptr;
    // Optional activation predicate (B-04 / W6-3d): when set, aheadDepth is active only while aheadActive(host) returns true.
    // Null = unconditional (default for all other fills).
    std::function<bool(const void*)> aheadActive;
    // AUD03-P1-17: when true, this owner fill serves ONLY requests with variant.param0 == requiredParam0,
    // allowing param0-scoped fills (e.g. PairGlobalFill param0 == 1) to coexist with default param0 == 0 readers/fills.
    bool hasRequiredParam0 = false;
    uint16_t requiredParam0 = 0;
    // Optional off-thread fallback predicate: when a render-thread-only lane owner fill shadows a
    // thread-safe base OwnerFill (e.g. P1CpuFill for native planar P010/P210 ahead frames that
    // bypass ConversionLoop / SourceFrameTap), Acquire on a worker thread may use the base fill
    // strictly when canFillOffThread(host, seq) returns true (preserving WrongThread otherwise).
    std::function<bool(const void*, uint64_t)> canFillOffThread;
    // F183 (Review Point 4): when true, Acquire refuses v.range == kRangeUnstamped visibly ("range_unstamped").
    bool requireRangeStamp = false;
};

// The lane's slots as the first G2 source (SkeletonAcquireLane.h binds it). Default variant only.
struct LaneSlotSource {
    enum class State : uint8_t { NotLaneProduct, Absent, Present, Pending, Failed, NoHandle, Released };
    struct Read {
        const uint8_t* cpu = nullptr;
        size_t cpuBytes = 0;
        GpuMemoHandle gpu;
        std::shared_ptr<const void> pin;
    };
    using VariantMatchFn = std::function<bool(ProductId, VariantKey)>;
    std::function<State(ProductId, uint64_t, AcquireForm, Read*)> read;   // render thread
    VariantMatchFn matchesVariant;                                        // G1: non-default variants served by the lane slot
    std::function<bool(ProductId)> dropped;   // regulator-dropped products (render thread)
    // Off the render thread (L-CORE s5): the CPU form's PUBLISHED bytes copied out through the lane's lease (never a slot
    // pointer: a ring slot is recycled by the render thread). Present = `copy` holds them; NotLaneProduct / Absent otherwise.
    std::function<State(ProductId, uint64_t, std::vector<uint8_t>* copy)> copyPublished;
    // QKP slice C (R14-73): the render thread asks the lane to make (product, frame) NOW, into the lane's slot for that frame,
    // for a frame AHEAD of the sealed render frame (the memo then reuses the lane's slot instead of making a second copy).
    // Ran = the frame is Published in the lane slot (made now, or already made); Claimed = a worker is writing it right now
    // (LanePending, visible, no wait); NotNode = not a lane product: the memo's own owner fill path; Declined = visible, `why`
    // names it. Mirrors AnalysisLane::AheadRun (the binder maps it); the memo never includes the lane header.
    enum class AheadNow : uint8_t { Ran, Claimed, NotNode, Declined };
    // `ownerMayFill` (Declined only, C5-SKREDS): the lane cannot make the frame in its slots now (beyond its slots / an input not
    // made), but the product's owner fill may make it in the memo's own spot: the memo runs the owner fill instead of declining.
    struct AheadNowResult {
        AheadNow kind = AheadNow::NotNode;
        const char* why = "";
        bool ownerMayFill = false;
    };
    std::function<AheadNowResult(ProductId, uint64_t)> aheadNow;   // render thread; null = the lane has no ahead claim
    const void* token = nullptr;   // the bound lane (BindLane / UnbindLane by token)
};

struct AcquireCounters {
    uint64_t reusedLane = 0;
    uint64_t reusedMemo = 0;
    uint64_t filledAtRead = 0;
    uint64_t ownerFillCalls = 0;   // == filledAtRead + declined / over-budget fills: proves "computed once"
    uint64_t reusedLaneCopy = 0;   // off the render thread: the lane's published bytes copied out (no recompute)
    // L-CORE M5 (coordinator ruling on B1-SEAL-VIA-ACQUIRE): the seal's own CPU live fill, counted in the same ledger.
    uint64_t sealComputed = 0;     // the seal computed the frame (no Acquire publication): published as the lane slot
    uint64_t sealReused = 0;       // the seal copied an Acquire publication (computed once, by the owner fill)
    // QKP slice C (R14-73). COUNTING BASIS of these three: LANE FRAMES of ONE product (a count of (product, frame) events). They are
    // not the declared history H (DeclaredFillHistory: frames of reader lag) and not the VRAM bytes basis of AheadNeed (gpuOnly).
    // aheadNow = Ran and the slot readable: made on this request. (A worker publishing between the slot read and the ask also
    // answers Ran: that frame is then counted here though it was made by the worker; rare, and it is never counted twice.)
    uint64_t laneAheadMade = 0;
    uint64_t workerAdopted = 0;   // C5-SKREDS MUST-1: lane frames a WORKER copied from an owner-fill publication (not recomputed)
    uint64_t sealComputedReduced = 0;  // seal live fills COMPUTED in the reduced (missing-input) form: a compute, not a reuse
    uint64_t workerReused = 0;         // the lane's worker skipped a frame the render thread had made first (nothing recomputed)
    // Frames COMPUTED for this product (any variant): owner fills that published + seal computes. The compute-once ledger.
    // Queue-keyed products (design s2.4/2.5): fills of a frame AHEAD of the render frame, render-time reuses of such a fill, and
    // the recompute of a frame after an invalidation (counted apart, so the compute-once ledger stays readable).
    uint64_t aheadFilled = 0;
    uint64_t aheadReused = 0;
    uint64_t invalidatedRecompute = 0;
    uint64_t discarded = 0;          // spots of dropped frames released (Discard)
    uint64_t planMiss = 0;           // an AHEAD fill measured above its reserve did not fit: refused, made at its render (s2.7 safety net)
    // R2: textures non-view GPU fills made through their OwnerGpuContext, the bytes, and the allocations it refused (over the reserve,
    // no device, device refusal).
    uint64_t gpuAllocMade = 0;
    uint64_t gpuAllocBytes = 0;
    uint64_t gpuAllocRefused = 0;
    uint64_t Computed() const { return filledAtRead + sealComputed + laneAheadMade - invalidatedRecompute; }
    uint64_t released = 0;
    uint64_t unavailable[size_t(AcquireCause::CauseCount)] = {};
    uint64_t Unavailable() const
    {
        uint64_t t = 0;
        for (uint64_t u : unavailable)
            t += u;
        return t;
    }
};

class SkeletonMemo {
public:
    static constexpr const char* kFallbackPrefix = "skeleton acquire ";

    // The owning unit of a product: the catalog's unit folder (ProductRows). "" = not in the catalog (no owner can register).
    static std::string OwnerUnitOf(ProductId id)
    {
        const Catalog::ProductRow* r = Catalog::RowOf(id);
        return r != nullptr && r->unit != nullptr ? std::string(r->unit) : std::string();
    }

    SkeletonMemo() = default;
    SkeletonMemo(const SkeletonMemo&) = delete;
    SkeletonMemo& operator=(const SkeletonMemo&) = delete;
    ~SkeletonMemo();

    // ---- setup ----

    enum class Registration : uint8_t { Registered, Replaced, NotOwner, NotInCatalog, AlreadyRegistered, BadDefaults };
    // G3: the ONE fill of (product, form). `unit` must be the catalog's owning unit (OwnerUnitOf); anything else is refused
    // and counted (Refusals, on the status lines). A second registration of a registered (product, form) is refused too:
    // a replacement (graph rebuild) is explicit, ReplaceOwnerFill.
    Registration RegisterOwnerFill(ProductId id, AcquireForm form, const std::string& unit, OwnerFill fill)
    {
        return Register(id, form, unit, std::move(fill), false);
    }
    Registration ReplaceOwnerFill(ProductId id, AcquireForm form, const std::string& unit, OwnerFill fill)
    {
        return Register(id, form, unit, std::move(fill), true);
    }
    // Removes a module registration (the unit must be the owner). False = none was registered.
    bool UnregisterOwnerFill(ProductId id, AcquireForm form, const std::string& unit);
    bool HasOwnerFill(ProductId id, AcquireForm form, VariantKey v = VariantKey()) const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return OwnerLocked(OwnerKey(id, form), v) != nullptr;
    }
    // L-CORE: the lane BINDS the memo: its slots become the first G2 source and its fills (the lane's CPU live computes) take
    // precedence over module registrations of the same (product, form) while bound. A second bind replaces the first (graph
    // rebuild: the new bundle binds before the old one ends). A fill for a product outside the catalog is ignored.
    void BindLane(LaneSlotSource src, std::map<std::pair<ProductId, AcquireForm>, OwnerFill> fills);
    // The lane `token` ends: its source and fills are dropped, ONLY if it is still the bound one (a rebuild bound a newer lane
    // first: nothing happens). Module registrations stay. True = unbound. RENDER THREAD ONLY (like BindLane): the Acquire ahead
    // branch asks the lane with the memo lock released and relies on this never running concurrently with it.
    bool UnbindLane(const void* token);
    bool LaneBound() const {
    	std::lock_guard<std::mutex> g(mutex_);
    	return bool(lane_.read) || bool(lane_.copyPublished);
    }
    uint64_t LaneBinds() const {
    	std::lock_guard<std::mutex> g(mutex_);
    	return laneBinds_;
    }
    // B6 H-1 / M-3 + F24/F142: OverloadArbiter FillOff sheds unprotected JobClass::Fill owner fills cleanly as
    // RegulatorDropped, while never shedding views (kRebasedPlanes, kP13SourceRing) or fills protected by an active reader.
    void SetOptionalFillsAllowed(bool allowed) {
    	std::lock_guard<std::mutex> g(mutex_);
    	optionalFillsAllowed_ = allowed;
    }
    bool OptionalFillsAllowed() const {
    	std::lock_guard<std::mutex> g(mutex_);
    	return optionalFillsAllowed_;
    }
    void SetProtectedFillProducts(std::vector<ProductId> ids) {
    	std::lock_guard<std::mutex> g(mutex_);
    	protectedFillIds_.clear();
    	for (ProductId id : ids)
    		protectedFillIds_.insert(id);
    }
    bool IsProtectedFill(ProductId id) const {
    	std::lock_guard<std::mutex> g(mutex_);
    	return protectedFillIds_.count(id) != 0;
    }

    // The render thread (the skeleton, every Begin). Not declared: CPU lane reads treat every thread as the render thread
    // (OnRenderThread), but GPU forms and renderThreadOnly fills are WrongThread on every thread (DeclaredRenderThread).
    void SetRenderThread(std::thread::id id) {
    	std::lock_guard<std::mutex> g(mutex_);
    	renderThread_ = id;
    }
    bool OnRenderThread() const {
    	std::lock_guard<std::mutex> g(mutex_);
    	return OnRenderThreadLocked();
    }
    // A frame whose memo spots were released (a request for it is FrameReleased).
    bool Released(uint64_t seq) const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return haveReleased_ && seq <= releasedThrough_;
    }
    // The memo's GPU working set as VRAM ledger LEVELS (amendment A5 / audit M6): one level per step of THE ahead ladder
    // (QueueWindow.h AheadLadderStates over the registered allocating GPU fills and the current window), non-increasing, so a short
    // grant gives the largest plan that fits, never 0. `mode` / `budget` = the S-C inputs (QueueWindow.h; null budget = not fed, no
    // S-C level). The top level is the full window (GpuNeedBytes).
    std::vector<uint64_t> GpuNeedLevels(QueueMode mode = QueueMode::Normal, const DelayBudget::Inputs* budget = nullptr) const;
    uint64_t GpuNeedBytes() const;
    // CB-C-5: the same levels (Normal mode, no budget) filled into the caller's reused buffer, without a heap allocation once the buffers
    // have grown. They are recomputed only when the INPUTS of the ladder changed (the window's back / aheadCompute and every costed GPU
    // fill's bytes, class and declared depth, compared by a signature, so a callback such as aheadActive is honoured too); otherwise the
    // cached levels are copied. Returns GpuNeedVersion() after the call.
    uint64_t GpuNeedLevelsInto(std::vector<uint64_t>& out) const;
    // Counts the recomputations GpuNeedLevelsInto made (a changed input signature): a caller whose last seen version is current knows
    // the need is unchanged.
    uint64_t GpuNeedVersion() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return needVersion_;
    }
    // True when the ahead plan (memory budget) actually lowered `id`'s planned ahead depth for `seq` below
    // the window's un-budgeted ahead depth (so callers report "memory" only when the budget cut the plan).
    bool AheadCutByBudget(ProductId id, uint64_t seq, VariantKey v = VariantKey()) const;
    // OnSeal calls so far (the skeleton seals once per Begin: with the lane after its seal, else directly).
    uint64_t Seals() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return seals_;
    }
    // GF-P2a MUST-7: frame `seq` is AHEAD of the render seal (render order, not the thread): a seal happened and seq is past it.
    // Read-only. False before the first seal (and after Clear): every frame counts as render order then.
    bool AheadOfSeal(uint64_t seq) const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return haveSealed_ && seq > lastSeal_;
    }
    uint32_t KeepFrames() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return keepFrames_;
    }
    uint64_t Refusals() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return refusals_;
    }
    // The renderer this memo belongs to (handed to every fill as OwnerFillRequest::host).
    void SetHost(const void* host)
    {
        std::lock_guard<std::mutex> g(mutex_);
        host_ = host;
    }
    const void* Host() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return host_;
    }
    bool HasLaneSource() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return static_cast<bool>(lane_.read) || static_cast<bool>(lane_.copyPublished);
    }
    bool IsAdmittedSeq(uint64_t seq) const
    {
        std::lock_guard<std::mutex> g(mutex_);
        if (!haveSealed_ || !windowSet_)
            return true;
        if (seq > lastSeal_ + uint64_t(ahead_) || seq > lastSeal_ + uint64_t(window_.aheadCompute))
            return false;
        if (seq > lastSeal_ && (stalledAcrossBump_ || IsPresentsStalledLocked()))
            return false;
        return true;
    }
    void SetLaneSource(LaneSlotSource src)
    {
        std::lock_guard<std::mutex> g(mutex_);
        lane_ = std::move(src);
    }
    // The skeleton GPU dispatcher exists (SkeletonModule wiring). Without it every GPU fill declines: NoGpuDispatcher.
    void SetGpuDispatcherPresent(bool present)
    {
        std::lock_guard<std::mutex> g(mutex_);
        gpuPresent_ = present;
    }
    // R2: the device side of the sanctioned GPU context (the skeleton GPU dispatcher; null when it goes). Render thread.
    void SetGpuDevice(IOwnerGpuDevice* device)
    {
        std::lock_guard<std::mutex> g(mutex_);
        gpuDevice_ = device;
    }
    // GF-P1 MUST-3: an owner GPU device is attached (SetGpuDevice non-null). Read-only; the binder keeps presence while one is.
    bool HasGpuDevice() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return gpuDevice_ != nullptr;
    }
    // R2 (audit S1): textures a reader still pinned when the device went: forgotten by the device (never destroyed through a device
    // that may be gone; the driver frees them with the device). Counted here and on the status lines (not silent).
    void NoteGpuForgotten(uint64_t textures, uint64_t bytes)
    {
        std::lock_guard<std::mutex> g(mutex_);
        gpuForgotten_ += textures;
        gpuForgottenBytes_ += bytes;
    }
    // R2: the GPU device goes (dispatcher release / device lost): every GPU spot is released now, retired ones too (their textures
    // are the device's), so no spot names a destroyed texture. Render thread, between fills.
    void ReleaseGpuSpots();
    // THE QUEUE WINDOW (core/QueueWindow.h; design s2.3): the memo keeps a frame's spots while the frame is in the queue and
    // admits fills up to current + ahead. Spots are released at the seal when the frame has LEFT the queue:
    //   f < min(seal - back, presented - history)   (the presented edge only when present facts were delivered)
    // never to make room. A window set once turns the admission on: a fill beyond the window is NotQueued (visible, counted).
    // The skeleton sets it at every Begin (slice B); SetKeepFrames below stays the B1 / test form (back only, no admission).
    void SetWindow(const QueueWindow& w);
    QueueWindow Window() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return window_;
    }
    // The last presented source frame (the AfterPresent feed); a frame is kept until it was presented (minus history).
    void NotePresented(uint64_t seq);
    // POD1-H3: clear monotonic presented tracking across sequence restarts / discontinuities / Clear().
    void ResetPresented();
    // A DROPPED frame (never rendered): its spots are released, every other frame is untouched (design s2.5).
    void Discard(uint64_t seq);
    // Same as Discard(seq), plus atomically records `seq` as dropped in the current epoch so subsequent Acquire
    // calls on any thread refuse to recompute the dropped frame (AcquireCause::FrameReleased) until cleared by
    // OnSeal release-edge advance, ResetPresented, BumpEpoch, or Clear.
    void DiscardDropped(uint64_t seq);
    bool IsDropped(uint64_t seq) const;
    void ClearDropped();
    // A DISCONTINUITY (flush, reset, live-queue reset, discontinuity, gap, format change): every spot of every frame is released
    // (ahead frames, the presenter queue, the history), the epoch moves, and the next fill of a released key is counted as
    // invalidatedRecompute. The vector-validity rule: one valid state, invalidated at discontinuities (design s2.5, owner Q1 a).
    enum class InvalidateCause : uint8_t { Flush, Reset, LiveQueueReset, Discontinuity, Gap, FormatChange, Count };
    static const char* InvalidateToken(InvalidateCause c);
    // Any thread (the queue thread's OnQueue, amendment A4 / audit M5): the epoch moves AT ONCE, so an Acquire that follows (on any
    // thread, before the next Begin) never sees a pre-flush spot: an entry of an older epoch is absent. Its bytes are released at the
    // next seal (OnSeal), never under the caller's lock. Every bump moves the epoch (a spot filled between two bumps is invalidated
    // by the second); the COUNT is coalesced per Begin interval: Reset then Flush is ONE discontinuity (audit SHOULD 11).
    // The admission stays ON across the bump (audit MUST 4): NotQueued, the ahead-compute / plan NotPlannedAhead and PresentsStalled
    // keep using the last seal's window until the next Begin re-derives it, so a fill between the flush and the next Begin is never
    // beyond the ceiling or the queue. Only the RELEASED numbering is reset (the numbering may restart after a discontinuity).
    void BumpEpoch(InvalidateCause cause);
    void Invalidate(InvalidateCause cause) { BumpEpoch(cause); }
    uint64_t Discontinuities() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return discontinuities_;
    }
    uint64_t Epoch() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return epoch_;
    }
    // The S3 admission link (design s2.7). What the memo's ahead work costs for `w`: one AheadCost per registered GPU fill that
    // allocates (its declared reserve, or the measured bytes of its largest result when larger, times the measured fills one render
    // frame holds: a per-picture keyed product holds several at once) and per CPU fill that has run (its
    // measured bytes; CPU bytes are not in the VRAM grant, listed for the cost ledger with bytesPerFrame 0 for the VRAM plan).
    // `budget`: the delay budget the scheduler plans the queue with (null = not fed: the ladder offers no S-C step and says so).
    AheadNeed MakeAheadNeed(const QueueWindow& w, QueueMode mode = QueueMode::Normal, const DelayBudget::Inputs* budget = nullptr) const;
    // `gpuOnly`: the VRAM view (GPU allocating fills, back = max(window back, the fills' declared history)).
    // `w` is described as given: the Configure-time admission (S-3a S3) plans a window BEFORE the memo has one set, so the memo's
    // no-window state never overrides the caller's window (GpuNeedLevels applies it to the memo's own window).
    AheadNeed AheadNeedLocked(const QueueWindow& w, QueueMode mode, const DelayBudget::Inputs* budget, bool gpuOnly) const;
    // The same, into `n` (its costs buffer is reused: no allocation once grown). AheadNeedLocked is this on a fresh AheadNeed.
    void FillAheadNeedLocked(AheadNeed& n, const QueueWindow& w, QueueMode mode, const DelayBudget::Inputs* budget, bool gpuOnly) const;
    // QKP-BCE read-only accessors (R14-61). Both read the registered owner fills (the bound lane's fill shadows a module's) under
    // the memo mutex and change nothing.
    // The window history term H's owner input: the largest DECLARED reader lag (OwnerFill::DeclaredHistory) of any registered
    // fill, CPU or GPU, view or not; 0 when no owner declares one.
    uint16_t DeclaredFillHistory() const;
    // One declared ahead demand: a registered fill whose consumers declared an ahead depth (OwnerFill::aheadDepth > 0).
    struct AheadDemand {
        uint16_t id = 0;     // ProductId
        uint8_t form = 0;    // 0 = CPU, 1 = GPU
        uint16_t depth = 0;  // the declared ahead REQUEST in frames (uncapped: DeriveWindow caps it and names the ceiling)
        JobClass cls = JobClass::Core;
        const char* by = nullptr;   // the requester (OwnerFill::aheadBy), null = unnamed
    };
    // Lock-free O(1) fast check (K#10): true iff ActiveAheadDemands() would be non-empty.
    bool HasAheadDemands() const
    {
        if (hasAheadDemands_.load(std::memory_order_acquire))
            return true;
        if (!hasConditionalAhead_.load(std::memory_order_acquire))
            return false;
        std::lock_guard<std::mutex> g(mutex_);
        bool found = false;
        auto active = [this](const OwnerFill& f) {
            return f.aheadDepth > 0 && (!f.aheadActive || f.aheadActive(host_));
        };
        ForEachMergedOwnerWithBypassLocked([&found, &active](uint32_t, const OwnerFill& f, const OwnerFill* bypass) {
            if (!found && (active(f) || (bypass != nullptr && active(*bypass))))
                found = true;
        });
        return found;
    }
    // The kAheadNeed term's input: every registered fill (lane fill shadowing a module's, except off-thread bypass fills
    // from owners_ which remain visible) declaring an ahead depth > 0, ordered by owner key. Empty = no consumer
    // (aheadCompute stays 0 / NoConsumer upstream).
    std::vector<AheadDemand> ActiveAheadDemands() const;
    // Read-only admission probe matching CheckAheadAdmittedLocked (mutates zero counters and zero lastCause_ entries).
    bool WouldAdmitAhead(ProductId id, uint64_t seq, const VariantKey& v = VariantKey()) const;
    // The plan the admission made (S3's PlanAhead / the interim PlanAheadLadder): an Acquire that would FILL a frame further ahead
    // of the render frame than its product's planned depth is NotPlannedAhead (visible, counted; the frame is made at its render).
    // A product the plan does not name keeps the window's ahead. Spots already attached are never released by a plan.
    void SetAheadPlan(const AheadPlan& plan)
    {
        std::lock_guard<std::mutex> g(mutex_);
        plan_ = plan;
        planSet_ = true;
    }
    AheadPlan Plan() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return plan_;
    }
    uint64_t Invalidations(InvalidateCause c) const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return c < InvalidateCause::Count ? invalidations_[size_t(c)] : 0u;
    }
    void SetKeepFrames(uint32_t frames)
    {
        std::lock_guard<std::mutex> g(mutex_);
        keepFrames_ = frames;
    }
    // The VRAM ledger's grant for the memo's GPU spots (SkeletonModule: the scratch-arena grant of the lane plan). Not granted
    // = every GPU fill declines (NoLedgerGrant); granted = GPU bytes are reserved against `bytes`.
    void SetGpuBudget(bool granted, uint64_t bytes)
    {
        std::lock_guard<std::mutex> g(mutex_);
        gpuGranted_ = granted;
        gpuBudget_ = bytes;
    }
    bool GpuGranted() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return gpuGranted_;
    }
    uint64_t GpuBudget() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return gpuBudget_;
    }
    // The producer fence completion (GPU retire): a released GPU spot whose recorded read fence is beyond it is kept. Without a
    // source, a spot with a noted read is held until teardown (shown on the status lines), never dropped under a GPU read.
    void SetFenceCompleted(std::function<uint64_t()> f)
    {
        std::lock_guard<std::mutex> g(mutex_);
        fenceCompleted_ = std::move(f);
    }
    // Product names for the status / Fallbacks text (the registry's tokens).
    void SetNames(const Registry* reg);

    // ---- G1-G5 ----

    // `laneAheadTried` (internal): set by the memo's own re-entry after the lane said NotNode, so the lane is asked once.
    AcquireResult Acquire(ProductId id, uint64_t seq, AcquireForm form, const VariantKey& vIn = VariantKey(), bool laneAheadTried = false);

    // A GPU reader recorded work that reads `r`'s texture up to `fence`: the spot is not retired before it completes.
    void NoteGpuRead(const AcquireResult& r, uint64_t fence);

    // L-CORE M5: the bound lane's seal reports what it did with a CPU live fill (SkeletonAcquireLane.h's lookup).
    void NoteSealComputed(ProductId id)
    {
        std::lock_guard<std::mutex> g(mutex_);
        ++counters_[id].sealComputed;
    }
    void NoteSealReused(ProductId id)
    {
        std::lock_guard<std::mutex> g(mutex_);
        ++counters_[id].sealReused;
    }
    // QKP slice C (R14-73): the lane's seal COMPUTED a frame of (id) in its REDUCED form (an input was missing at the seal, so the
    // law ran with that input absent: AnalysisLane.h's seal live fill, `missing != 0`). A compute, not a reuse: it is a different
    // result from the full form, so it is counted apart from sealComputed and Computed() (the published-lookup is never asked).
    void NoteSealComputedReduced(ProductId id)
    {
        std::lock_guard<std::mutex> g(mutex_);
        ++counters_[id].sealComputedReduced;
    }
    // QKP slice C (R14-73): the lane's worker skipped a frame of (id) the render thread had made first.
    void NoteWorkerReused(ProductId id)
    {
        std::lock_guard<std::mutex> g(mutex_);
        ++counters_[id].workerReused;
    }
    // C5-SKREDS MUST-1: a lane worker adopted an owner-fill publication (BindLaneToMemo's SetWorkerAdopt). Lane threads.
    void NoteWorkerAdopted(ProductId id) {
    	std::lock_guard<std::mutex> g(mutex_);
    	++counters_[id].workerAdopted;
    }
    // HIGH-3c: clears any stale unavailable cause on `id` when the bound lane seals a valid product directly
    // (without an explicit memo->Acquire call for `id`), preventing one-frame transient declines from staying
    // latched permanently. Lock-free fast path when no product has an engaged cause.
    void NoteServed(ProductId id) {
    	if (lastCauseEmpty_.load(std::memory_order_acquire))
    		return;
    	std::lock_guard<std::mutex> g(mutex_);
    	Served(id);
    }
    // The seal's question (SkeletonAcquireLane.h): did a reader publish the default CPU form of (id, seq)? Copies it.
    bool CopyPublished(ProductId id, uint64_t seq, uint8_t* dst, size_t n, VariantKey v = VariantKey()) const;
    // Non-blocking sibling of CopyPublished: returns false immediately if the entry is Entry::Filling.
    bool TryCopyPublished(ProductId id, uint64_t seq, uint8_t* dst, size_t n, VariantKey v = VariantKey()) const;
    // Scoped guard held by an OwnerFill while waiting on a lane SlotSet slot (Claimed/Writing):
    // marks its Entry::Filling with waitingOnLane = true under mutex_ and calls cv_.notify_all() so any
    // CopyPublished caller (e.g. LaneRunner::PrepareJob adopt_ holding SlotState::Claimed) immediately
    // wakes and breaks the AB-BA cycle, while non-waiting fills (e.g. TooEarly active U3 compute) still
    // deduplicate cleanly via CopyPublished.
    class LaneWaitGuard {
    public:
        LaneWaitGuard() = default;
        LaneWaitGuard(SkeletonMemo* memo, std::shared_ptr<void> entryPin)
            : memo_(memo), entryPin_(std::move(entryPin)) {}
        ~LaneWaitGuard() { Release(); }
        LaneWaitGuard(const LaneWaitGuard&) = delete;
        LaneWaitGuard& operator=(const LaneWaitGuard&) = delete;
        LaneWaitGuard(LaneWaitGuard&& o) noexcept
            : memo_(o.memo_), entryPin_(std::move(o.entryPin_)) { o.memo_ = nullptr; }
        LaneWaitGuard& operator=(LaneWaitGuard&& o) noexcept
        {
            if (this != &o) {
                Release();
                memo_ = o.memo_;
                entryPin_ = std::move(o.entryPin_);
                o.memo_ = nullptr;
            }
            return *this;
        }
        void Release();
    private:
        SkeletonMemo* memo_ = nullptr;
        std::shared_ptr<void> entryPin_;
    };
    LaneWaitGuard EnterLaneWait(ProductId id, uint64_t seq, AcquireForm form, VariantKey v = VariantKey());
    // AUD03-P2-14: copies up to maxBytes of a Ready CPU memo entry (current epoch) and reports total byte length.
    size_t CopyPublishedPrefix(ProductId id, uint64_t seq, uint8_t* dst, size_t maxBytes,
                               VariantKey v = VariantKey(), size_t* outTotalBytes = nullptr) const;
    // AUD03-P1-15 / AUD03-P1-17: non-blocking, non-mutating read of already-published CPU payload (memo or lane slot)
    // without invoking OwnerFill, waiting on in-flight fills, or mutating lastCause_ / Decisions().
    AcquireResult TryReadPublishedCpu(ProductId id, uint64_t seq, VariantKey v = VariantKey()) const;
    AcquireResult TryReadPublishedGpu(ProductId id, uint64_t seq, VariantKey v = VariantKey()) const;
    // Non-mutating Ready CPU checks (current epoch, zero Fail() mutation / allocation).
    bool HasReadyCpu(ProductId id, uint64_t seq, VariantKey v = VariantKey(), size_t* outBytes = nullptr) const;
    size_t PublishedCpuBytes(ProductId id, uint64_t seq, VariantKey v = VariantKey()) const {
    	size_t n = 0;
    	return HasReadyCpu(id, seq, v, &n) ? n : size_t(0);
    }
    // Non-mutating ahead admission check sharing the exact single source of truth with Acquire() (POD1-M7, HIGH-3).
    bool CheckAheadAdmitted(ProductId id, uint64_t seq, AcquireCause& causeOut, VariantKey v = VariantKey()) const
    {
        std::lock_guard<std::mutex> g(mutex_);
        const OwnerFill* ow = OwnerLocked(OwnerKey(id, AcquireForm::Gpu), v);
        if (ow == nullptr)
            ow = OwnerLocked(OwnerKey(id, AcquireForm::Cpu), v);
        return CheckAheadAdmittedLocked(id, seq, v.Canonical(ow != nullptr ? ow->defaults : VariantKey()), causeOut);
    }

    // Lifetime: frame `seq` is sealed; memos of frames <= seq - 1 - keepFrames are released (pinned results stay valid; GPU spots
    // under a read fence are retired when it completes). Frame numbers going back (a new epoch) release everything first,
    // Filling entries included (orphaned: their filler finishes, nothing is counted). Entries are destroyed after the lock.
    void OnSeal(uint64_t seq);
    // A discontinuity (graph rebuild, resync): every memo released; frames are accepted again from any seq.
    void Clear();

    // ---- diagnostics ----

    AcquireCounters CountersOf(ProductId id) const
    {
        std::lock_guard<std::mutex> g(mutex_);
        const auto it = counters_.find(id);
        return it == counters_.end() ? AcquireCounters() : it->second;
    }
    size_t MemoCount() const {
    	std::lock_guard<std::mutex> g(mutex_);
    	return memo_.size();
    }
    size_t RetiredPending() const {
    	std::lock_guard<std::mutex> g(mutex_);
    	return retired_.size();
    }
    uint64_t GpuBytes() const {
    	std::lock_guard<std::mutex> g(mutex_);
    	return gpuBytes_;
    }
    uint64_t CpuBytes() const {
    	std::lock_guard<std::mutex> g(mutex_);
    	return cpuBytes_;
    }
    // One line per product asked: "skeleton acquire: p1_half_luma 12 reused (lane 10, memo 2), 1 filled at read, 0 unavailable".
    std::vector<std::string> StatusLines() const;
    // G5: one engaged Fallbacks entry per product whose last Acquire was Unavailable ("skeleton acquire <token>": cause, frame);
    // released when it is served again. The skeleton adds them to its Fallbacks list (Ctrl+I, Config status, Ctrl+Alt+D).
    std::vector<FallbackCatalog::Decision> Decisions() const;
    // The current Unavailable cause text of a product ("" = served / never asked).
    std::string LastCause(ProductId id) const;
    // Frame-invariant form of LastCause (strips per-frame ", frame <seq>" / "for frame <seq>" suffixes
    // so steady-state FallbackCatalog / RepeatRenderReuse signatures do not churn every frame).
    std::string LastFallbackCause(ProductId id) const;
    // Number of threads currently blocked waiting on an in-flight fill (deterministic sync helper for contention tests).
    size_t ActiveWaiterCount() const {
    	std::lock_guard<std::mutex> g(mutex_);
    	return waitingOn_.size();
    }
    // True when an active Entry::Filling for (id, seq, form, v) currently holds an EnterLaneWait guard.
    bool HasLaneWaiter(ProductId id, uint64_t seq, AcquireForm form, VariantKey v = VariantKey()) const;

    // F34 Review Point 2: Per-frame latched split form decided once before the first reader of frame `seq` runs.
    // Once latched for `seq` in the current epoch, subsequent LatchFrameSplitForm calls keep the first latched form
    // so every reader of frame `seq` receives the exact same splitLaw.
    FrameSplitForm LatchFrameSplitForm(uint64_t seq, uint8_t splitLaw, const char* fallbackReason = "");
    FrameSplitForm FrameSplitFormOf(uint64_t seq, bool* latchedOut = nullptr) const;
    // F34 Review Point 3: Count visible mixed-pair fallbacks to Single/Single on cross-frame comparisons.
    void NoteMixedPairFallback()
    {
        std::lock_guard<std::mutex> g(mutex_);
        ++mixedPairFallbacks_;
    }
    uint64_t MixedPairFallbacks() const
    {
        std::lock_guard<std::mutex> g(mutex_);
        return mixedPairFallbacks_;
    }

private:
    struct Key {
        ProductId id;
        uint64_t seq;
        uint8_t form;
        VariantKey variant;
        bool operator<(const Key& o) const
        {
            if (id != o.id) return id < o.id;
            if (seq != o.seq) return seq < o.seq;
            if (form != o.form) return form < o.form;
            return variant < o.variant;
        }
    };
    struct Entry {
        enum State : uint8_t { Filling, Ready, Declined } state = Filling;
        AcquireCause cause = AcquireCause::None;
        std::string declineReason;
        ProductId id = kNoProduct;
        uint64_t seq = 0;
        bool gpuForm = false;
        bool orphaned = false;     // released from the memo (while filling or after): its bytes are no longer counted
        bool frameScoped = false;  // OwnerFill::frameScoped: released at the next OnSeal
        bool releaseAfterRender = false;  // Scope::AheadUntilRender: kept while seq >= lastSeal, then released immediately
        uint64_t epoch = 0;        // the memo epoch it was filled in (an older one is absent: BumpEpoch)
        uint8_t keep = 0;          // OwnerFill::DeclaredHistory()
        bool ahead = false;        // filled while its frame was ahead of the render frame
        bool aheadReuseCounted = false;
        bool waitingOnLane = false;   // filler thread is currently waiting on a lane SlotSet slot (breaks AB-BA with CopyPublished)
        uint64_t reserved = 0;     // GPU bytes counted in gpuBytes_
        uint64_t readFence = 0;    // NoteGpuRead
        std::thread::id filler;    // the thread running the fill (cycle detection while Filling)
        std::vector<uint8_t> bytes;
        GpuMemoHandle gpu;
    };

    static uint32_t OwnerKey(ProductId id, AcquireForm f) { return (uint32_t(id) << 1) | (f == AcquireForm::Gpu ? 1u : 0u); }

    // Waiting for `e` (Filling) would close a cycle: following "the filler of e waits for the fill of ..." reaches this thread
    // (or, when breakOnLaneWait is true, reaches a filler waiting on a lane SlotSet slot).
    bool WaitWouldCycleLocked(const std::shared_ptr<Entry>& e, bool breakOnLaneWait = false) const;

    struct FillingKey {
        const SkeletonMemo* memo;
        Key key;
    };
    // The fills this thread runs, by memo instance (G0 audit S2: one memo's fill asking another memo is not re-entrant).
    static std::vector<FillingKey>& FillingOnThisThread();
    // The release edge at seal `seq` for a spot declaring `entryKeep` history frames: frames below it have left the queue.
    uint64_t EdgeLocked(uint64_t seq, uint8_t entryKeep) const;
    // P16-LATCH-EVIDENCE: is frame `seq` released FOR THIS OWNER? OnSeal keeps an owner's spots down to EdgeLocked(seal, its
    // DeclaredHistory()), so a frame inside that window that no reader has filled yet is not released for the owner either: it
    // fills once at read (a lagging reader inside the declared window, e.g. the source-resolution monitor's worker), and a frame
    // below the owner's edge is refused (FrameReleased), never recomputed. An owner declaring no history uses the memo's line
    // unchanged; the owner's edge is never above it, so this only ever serves frames the owner's own spots would still hold.
    bool ReleasedForOwnerLocked(uint64_t seq, const OwnerFill* ow) const;
    struct VariantOwnerKey {
        uint32_t baseKey = 0;
        uint16_t param0 = 0;
        bool operator<(const VariantOwnerKey& o) const
        {
            if (baseKey != o.baseKey) return baseKey < o.baseKey;
            return param0 < o.param0;
        }
    };
    const OwnerFill* OwnerLocked(uint32_t k, const VariantKey& v = VariantKey()) const;
    static bool IsOffThreadBypass(const OwnerFill& f)
    {
        return static_cast<bool>(f.fill) && !f.renderThreadOnly && static_cast<bool>(f.canFillOffThread);
    }
    // COR-11: zero-alloc two-pointer merge over sorted owners_ and laneOwners_ in ascending key order;
    // laneOwners_ shadows owners_ except off-thread bypass fills (passed as the third arg). Caller holds mutex_.
    template <class Fn>
    void ForEachMergedOwnerWithBypassLocked(Fn&& fn) const
    {
        auto o = owners_.begin();
        auto l = laneOwners_.begin();
        const auto oEnd = owners_.end();
        const auto lEnd = laneOwners_.end();
        while (o != oEnd && l != lEnd) {
            if (o->first < l->first) {
                fn(o->first, o->second, static_cast<const OwnerFill*>(nullptr));
                ++o;
            } else if (l->first < o->first) {
                fn(l->first, l->second, static_cast<const OwnerFill*>(nullptr));
                ++l;
            } else {
                const bool canBypass = (l->first & 1u) == 0u
                    && static_cast<bool>(l->second.fill)
                    && l->second.renderThreadOnly
                    && IsOffThreadBypass(o->second);
                fn(l->first, l->second, canBypass ? &o->second : static_cast<const OwnerFill*>(nullptr));
                ++o;
                ++l;
            }
        }
        for (; o != oEnd; ++o)
            fn(o->first, o->second, static_cast<const OwnerFill*>(nullptr));
        for (; l != lEnd; ++l)
            fn(l->first, l->second, static_cast<const OwnerFill*>(nullptr));
        for (const auto& vo : variantOwners_)
            fn(vo.first.baseKey, vo.second, static_cast<const OwnerFill*>(nullptr));
    }
    bool OnRenderThreadLocked() const
    {
        return renderThread_ == std::thread::id() || renderThread_ == std::this_thread::get_id();
    }

    // True only when the render thread was declared AND this is it: the gate of GPU forms and renderThreadOnly fills.
    bool OnDeclaredRenderThreadLocked() const
    {
        return renderThread_ != std::thread::id() && renderThread_ == std::this_thread::get_id();
    }

    void RefreshHasAheadDemandsLocked();

    Registration Register(ProductId id, AcquireForm form, const std::string& unit, OwnerFill fill, bool replace);

    static AcquireResult ResultOf(const std::shared_ptr<Entry>& e, AcquireStatus st);

    std::string NameOfLocked(ProductId id) const;

    AcquireResult Fail(AcquireCounters& c, ProductId id, uint64_t seq, AcquireCause cause);
    void Served(ProductId id)
    {
        lastCause_.erase(id);
        lastCauseSeq_.erase(id);
        lastCauseRetryableAhead_.erase(id);
        if (lastCause_.empty())
            lastCauseEmpty_.store(true, std::memory_order_release);
    }
    void ServedIfAtOrAfter(ProductId id, uint64_t seq)
    {
        const auto it = lastCauseSeq_.find(id);
        if (it == lastCauseSeq_.end() || seq >= it->second) {
            Served(id);
            return;
        }
        const auto ra = lastCauseRetryableAhead_.find(id);
        if (ra != lastCauseRetryableAhead_.end() && ra->second)
            Served(id);
    }

    bool IsPresentsStalledLocked() const;

    bool CheckAheadAdmittedLocked(ProductId id, uint64_t seq, const VariantKey& v, AcquireCause& causeOut) const;

    void EvictStaleLocked(std::map<Key, std::shared_ptr<Entry>>::iterator it);

    // Release the entries `pred` names. GPU spots under an incomplete read fence go to retired_; the rest to `drop`.
    template <class Pred>
    void ReleaseIfLocked(Pred pred, std::vector<std::shared_ptr<Entry>>& drop)
    {
        bool haveDone = false;
        uint64_t done = 0u;
        for (auto it = memo_.begin(); it != memo_.end();) {
            Entry& e = *it->second;
            if (!pred(e)) {
                ++it;
                continue;
            }
            if (e.state == Entry::Ready)
                ++counters_[e.id].released;
            if (e.gpuForm)
                gpuBytes_ -= e.reserved;
            else
                cpuBytes_ -= e.bytes.size();
            e.reserved = 0;
            e.orphaned = true;
            if (e.gpuForm && e.state == Entry::Ready) {
                if (!haveDone) {
                    done = fenceCompleted_ ? fenceCompleted_() : 0u;
                    haveDone = true;
                }
                if (e.readFence > done)
                    retired_.push_back(it->second);
                else
                    drop.push_back(it->second);
            } else {
                drop.push_back(it->second);
            }
            it = memo_.erase(it);
        }
    }
    void RetireCompletedLocked(std::vector<std::shared_ptr<Entry>>& drop);
    static void NoteAcquireFill(const std::string& unit, uint64_t seq, AcquireForm form, const VariantKey& v, const void* caller);
    bool NoteThisFillLocked(const Key& key, bool zeroWorkView, const void* resource, uint64_t epoch);

    struct ViewRecord {
        const void* resource = nullptr;
        uint64_t epoch = 0;
    };
    static constexpr size_t kMaxViewRecords = 256;
    std::map<Key, ViewRecord> viewRecords_;   // the last zero-work view noted per key (ComputeOnce only); guarded by mutex_

    mutable std::mutex mutex_;
    mutable std::condition_variable cv_;
    std::map<uint32_t, OwnerFill> owners_;        // module registrations
    std::map<VariantOwnerKey, OwnerFill> variantOwners_;   // param0-scoped module registrations (hasRequiredParam0 == true)
    std::map<uint32_t, OwnerFill> laneOwners_;    // the bound lane's fills (precedence while bound)
    std::atomic<bool> hasAheadDemands_{ false };  // K#10: mirrors unconditional ActiveAheadDemands() non-empty
    std::atomic<bool> hasConditionalAhead_{ false };  // B-04: at least one fill declares aheadDepth > 0 with aheadActive predicate
    std::thread::id renderThread_;                // none = CPU lane reads treat every thread as the render thread; GPU / renderThreadOnly = WrongThread
    uint64_t laneBinds_ = 0;
    uint64_t seals_ = 0;
    // The queue window (SetWindow; design s2.3).
    bool windowSet_ = false;
    mutable AheadNeed needScratch_;            // CB-C-5: GpuNeedLevelsInto's reused input buffer (under mutex_)
    mutable std::vector<uint64_t> needLevels_; // the levels of needSig_
    mutable uint64_t needSig_ = 0;
    mutable bool needCached_ = false;
    mutable uint64_t needVersion_ = 0;
    uint16_t ahead_ = 0;
    uint16_t history_ = 0;
    bool presentKnown_ = false;
    bool presentNoted_ = false;   // NotePresented (the AfterPresent feed) delivered present facts: they persist across windows
    uint64_t presented_ = 0;
    QueueWindow window_;
    uint64_t epoch_ = 0;
    std::atomic<uint64_t> epochAtomic_{ 0 };
    uint64_t discontinuities_ = 0;
    bool bumpedThisInterval_ = false;
    std::vector<std::shared_ptr<Entry>> stale_;   // old-epoch spots taken out by an Acquire: destroyed at the next seal
    uint64_t invalidations_[size_t(InvalidateCause::Count)] = {};
    std::set<Key> invalidatedKeys_;
    std::map<uint32_t, uint64_t> measuredBytes_;   // the largest result size per (product, form)
    // Per (product, form): the most GPU results of one seq held in the memo at once (counted at each fill from the live entries),
    // i.e. the fills one render frame holds. Reset at Clear() and BumpEpoch: a new graph / epoch measures its own occupancy.
    std::map<uint32_t, uint32_t> fillsPerFrame_;
    AheadPlan plan_;
    bool planSet_ = false;
    const void* host_ = nullptr;
    std::map<Key, std::shared_ptr<Entry>> memo_;
    std::vector<std::shared_ptr<Entry>> retired_;
    mutable std::map<std::thread::id, std::shared_ptr<Entry>> waitingOn_;   // a thread -> the Filling entry it waits for (cycle detection)
    std::map<ProductId, AcquireCounters> counters_;
    std::map<ProductId, std::string> names_;
    std::map<ProductId, std::string> lastCause_;
    std::map<ProductId, uint64_t> lastCauseSeq_;
    std::map<ProductId, bool> lastCauseRetryableAhead_;
    std::atomic<bool> lastCauseEmpty_{ true };
    LaneSlotSource lane_;
    std::function<uint64_t()> fenceCompleted_;
    bool gpuPresent_ = false;
    IOwnerGpuDevice* gpuDevice_ = nullptr;   // R2: the sanctioned GPU context's device (SetGpuDevice)
    uint64_t gpuForgotten_ = 0, gpuForgottenBytes_ = 0;   // R2 audit S1: pinned owner textures left to the device's teardown
    bool gpuGranted_ = false;
    uint64_t gpuBudget_ = 0;
    uint64_t gpuBytes_ = 0;
    uint64_t cpuBytes_ = 0;
    uint32_t keepFrames_ = 0;
    uint64_t refusals_ = 0;
    std::string refusalText_;
    bool haveReleased_ = false;
    uint64_t releasedThrough_ = 0;
    bool haveSealed_ = false;
    uint64_t lastSeal_ = 0;
    bool numberingMayRestart_ = false;   // a BumpEpoch since the last seal (the released numbering was reset)
    bool stalledAcrossBump_ = false;     // audit MUST 4: PresentsStalled latched across BumpEpoch until next seal/window/present
    bool optionalFillsAllowed_ = true;   // B6 H-1 / M-3: false when OverloadArbiter enters FillOff
    std::set<ProductId> protectedFillIds_; // F24/F142: Fill-class products kept under FillOff (views + active reader inputs)
    std::set<Key> discardedInFlightKeys_; // B6 L-1: keys evicted while Entry::Filling stay refused as FrameReleased
    std::set<uint64_t> droppedSeqs_;      // Queue-dropped frames in this epoch refused atomically under mutex_
    std::map<uint64_t, FrameSplitForm> frameSplitForms_; // F34 Point 2: immutable per-frame latched splitLaw in current epoch
    uint64_t mixedPairFallbacks_ = 0;     // F34 Point 3: visible counter of mixed Multi/Single pair fallbacks to Single
};

}  // namespace VpSkeleton
