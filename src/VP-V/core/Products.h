// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Indicator.h"
#include "QueueFrames.h"
#include "RingContract.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

// Skeleton S0: the product registry (design doc 25 section B1). A product is a piece of analysis
// DATA made once per source frame (a re-base decision, half luma, a vector pair, ...). Each
// product declares its inputs (other products with a lag, the source frame, settings domains), its
// backend, history, size, the Indicator counters it honours, its tier, residency and variant kind.
// Components declare which products they CONSUME (ConsumerDecl); the graph (ProductGraph.h) keeps
// only the closure of what active consumers need, each product once.
//
// Header-only, pure C++14, no Windows, no GPU. The cost figures are planning estimates on the
// reference card (computeScale 1.0 = the RTX 3050 Ti laptop) at 1920x1080; measured per-product
// costs (PassTimers) replace them in the tier plan (CardProfile.h).
namespace VpSkeleton {

using ProductId = uint16_t;
constexpr ProductId kNoProduct = 0xFFFFu;

// The first products (design B9). P2m is the matcher pair: the motion product on cards without an
// optical-flow engine (B6). It is a separate id because its result is not identical to P2's.
enum : ProductId {
    kP0RebaseDecision = 0,
    kP1HalfLuma,
    kP2VectorPair,
    kP2mMatcherPair,
    kP3AnalysisField,
    kP4SourceStats,
    kP5MonitorTiles,
    kP6EntranceAhead,
    kFirstProductCount
};

// The camera-linking products (plan 45 section 1, K0). Appended AFTER the first products so the
// first ids and kFirstProductCount stay exactly as they were. SkeletonProducts() below is the one
// assembly point (later phases append region evidence and the light-level map there, in fixed order).
//   P7 camera fit       the per-frame global camera-motion fit (CPU), seeded by its own previous frame
//   P8 camera labels    the per-16x16-block camera/object label field (compute)
//   P9 camera smoothed  P7 smoothed over a look-ahead of +-kMaxCameraLead frames (needs the queue)
enum : ProductId {
    kP7CameraFit = kFirstProductCount,
    kP8CameraLabels,
    kP9CameraSmoothed,
    kCameraProductEnd
};

// SA0 (skeleton adoption, doc 51 section 3): the shared products after the camera products. Ids and order are FIXED
// (SA2 defines P10/P10c with exactly these names; SkeletonProducts() is the one assembly point).
//   P10  grain split          shared grain-free picture + grain layer of the source (GPU, gap)
//   P10c chroma split         the Cb/Cr extension, read only by the chroma-from-luma grain guard
//   P11  region block stats   per-block statistics (mean/var/gradient/tensor/Laplacian) + E1/E2/E3 band energies (re_s2) and N (re_s4.w)
//   P12  light level          the 16 KB perceptual LUT + per-block light level (WP2 reserved)
//   P13  source ring          VIEWS of the unpacked planes of the queued frames (owned by queue/upload): 0 extra bytes
//   td.blocks / td.memory / td.anchor_pass     (v1: td.analysis / td.refstore / td.admission) TemporalDetail's products, redefined by doc 72 (unit v2)
//   P14  source identity      the held-state source record (axes, kernel, codec class, quality tier; CPU, ~256 B). No live fill:
//                             consumers read the latest sealed record and fall back to the classical value when it is stale
enum : ProductId {
    kP10GrainSplit = kCameraProductEnd,
    kP10cGrainSplitChroma,
    kP11RegionBlockStats,
    kP12LightLevel,
    kP13SourceRing,
    kTdBlocks,            // id 16 (v1: td.analysis): per-block TD state (motion + lighting layer), unit v2
    kTdMemory,            // id 17 (v1: td.refstore): the whole budget-governed store (slots, bands, chroma), unit v2
    kTdAnchorPass,        // id 18 (v1: td.admission): the anchor-repair pass, Transient arena, unit v2
    kSourceIdentity,      // P14 (doc 61 D-SID1): HELD-STATE source identity record
    // Doc 72 (R1-W1-RES round 2): appended in the planned order after P14. Ids 16-18 above keep their numbers with new tokens.
    kP7gCameraGuide,      // 20 p7g_camera_guide  camera guidance (doc 56; was claimed as kSkeletonProductEnd by CameraGuideProduct.h, unregistered)
    kCodingEvidence,      // 21 coding_evidence (P16): per-8x8 coding evidence, fused with P11 (U13 CodingEvidence)
    kQualityPattern,      // 22 quality_pattern (P15): per-frame LANE product, role at lead 2 (not P14's held state)
    kQualityPatternCausal,// 23 quality_pattern.causal (P15c): the short-queue substitute of P15
    kRefinedField,        // 24 refined_field (P3r): refined per-block vectors + confidence (U15 FieldRefine; owner: vector engine)
    kTdAnchorRefs,        // 25 td.anchor_refs: received luma of the last anchors (budget-governed)
    kTdDelta,             // 26 td.delta: lane -> render hand-off of the repair delta
    kTdMaps,              // 27 td.maps: THE consumer-facing per-block map product (U19 TdMapsView)
    kTdTrailSummary,      // 28 td.trail_summary: per-frame CPU summary for source identity / status
    // Wave S2 (SID lead request, doc 78 section 6): appended after the doc 72 list, never before it.
    kSourceGeometry,      // 29 source_geometry (P14g): HELD-STATE measured + applied source geometry (SourceGeometry unit v1)
    // THE fixed id table of the wave-S2 products (owner decision R14-95, 11-14; this file's owner is L-CORE). Explicit numbers: nobody else
    // reassigns them, a lane lands its product by declaring it under its number (and removes the number from kReservedProductIds).
    // Id 30 (lead 8 allocation 30, 11-14; lead 12 R1: ids fixed, no renumbering) is registered by AppendBandMemoProduct together with its owner
    // fill (repair/grain_split/BandMemoFill.h; R13-8, 102b B3-ID30-EXCLUSIONS, LB3-BAND-MEMO-GPU; C8 slice 8, coreplan-C8-8-U2).
    kBandMemo = 30,       // 30 band_memo (BandMemo: the per-frame low band of the grain unit; owner repair/grain_split)
    kEdgeMap = 31,        // 31 edge_map (C3 fixed id table; per-frame memo of the source-luma Sobel; readers: L-FOCUS focus map, L-B5 busy-edge; X5 AdaptiveDownscale acquires a stage/domain variant in CJ-3 (owner 11-14 16:43 (3); frozen 17:19; 102b X5-EDGEMAP-CJ3, KEDGEMAP-RULE3 UPDATE :523); later deband guard, occlusion, TD); lead 8 allocation 31, 05:2x 11-14
    kFocusMap = 32,       // 32 focus_map (P17, job #1 L-FOCUS, owner 11-12 22:16 / 22:18): per P11 block defocus level, focus change, confidence, flags; built ON kEdgeMap (owner 11-14 05:25); owner input/source_analysis/focus_map
    kRoomLight = 33,      // 33 room_light (CF-1 CAM-2: HELD STATE, the smoothed room light the LED intent publishes; read by the appearance stage)
    kComposedVectors = 34,// 34 composed_vectors (ECV: VpComposed::Product, modules/motion/estimation/composed; the code has landed, the id stays RESERVED until its registry decl + reader row land, lead ruling SHOULD S3)
    kP10gGrainLevel = 35, // 35 grain.level (P10g, refs/120 T3; coreplan-C10-15b-PC-grain.md:19): per-16-px-block grain level from P10, owner fill
                          // (grain_split/GrainLevelGpu.h); first reader the CF hybrid upscaler (replaces its interim ReadGrain seam)
    // Id 36 (CP-A1-D4-CAMLABEL-FIELDCOPY, renumbered 35 -> 36 per lead20/compose-CE-p7f-renumber.md): the P7 fit field, published WITH P7 by the camera worker and read by P8.
    kCameraFitField = 36, // 36 p7f_camera_fit_field (CPU, declared lane product; the field the P7 record was fitted from)
    // Id 37 (brief C, owner 2026-11-28 19:45 / ~20:50; L-CORE approval coordinator 11-29 10:25, append-only): the shared face product.
    kFaceMask = 37,       // 37 face.mask: per-16-px-cell face confidence u8 + quarter-res soft mask, lag 0, owner input/source_analysis/face
    // Id 38 (CF-D D1, owner 11-29 OD:1126 / OQ1 option 1; append-only): the planes of the frame AFTER scaling.rebase, owner scaling/rebase.
    kRebasedPlanes = 38,  // 38 rebased_planes: GPU views of the re-based slot planes (0 bytes), keyed per plane at StageAfter(scaling.rebase)
    // Id 39 (F34 M3, 2026-12-26): kept single-frame D band (R32F, 4 B/px) extracted once from P10 per frame for the grain window.
    kP10dSingleSplitD = 39, // 39 grain.split.d: single-frame R32F D band kept across the declared grain window (full P10 stays frame-scoped)
    // Id 40 (CAMERA-BUILD-SPEC-2 s6, 2026-12-28): per-pair scene camera record produced inside MotionWarp::Estimate (read-only owner fill).
    kSceneCamera = 40,      // 40 scene_camera: 1080p-reference homography + inverse + summary record (CPU SystemRam POD)
    kSkeletonProductEnd = 41
};
static_assert(kSourceGeometry == 29 && kBandMemo == kSourceGeometry + 1 && kP10gGrainLevel == kComposedVectors + 1
              && kCameraFitField == kP10gGrainLevel + 1 && kFaceMask == kCameraFitField + 1 && kRebasedPlanes == kFaceMask + 1
              && kP10dSingleSplitD == kRebasedPlanes + 1 && kSceneCamera == kP10dSingleSplitD + 1
              && kSkeletonProductEnd == kSceneCamera + 1,
              "the fixed product-id table: 29 source_geometry, 30..34 as listed, 35 grain.level, 36 camera fit field, 37 face.mask, "
              "38 rebased_planes, 39 grain.split.d, 40 scene_camera, End 41");

// Ids of the fixed table whose product has not landed: the registry has an ABSENT slot there (a default ProductDecl with id kNoProduct: no
// token, no inputs, no reader row, no catalog row), so ids stay indexes and Size() == kSkeletonProductEnd. Registry::Validate accepts an
// absent slot ONLY at a listed id and rejects a real declaration at a listed id; Has() is false for an absent slot, so any input naming one
// fails closed ("unknown input product"). The lane that lands a product declares it under its fixed number and deletes the number here.
constexpr std::array<ProductId, 0> kReservedProductIds{};
constexpr size_t kReservedProductCount = 0;
constexpr bool IsReservedProduct(ProductId /*id*/)
{
    return false;
}
// The planned token of a reserved id (shown in the product-graph doc and the Ctrl+Alt+D status line; "" for any other id).
constexpr const char* ReservedProductName(ProductId /*id*/)
{
    return "";
}

// v1 names of ids 16-18 (kept so existing readers compile; the tokens and contracts are the v2 ones above).
constexpr ProductId kTdAnalysis = kTdBlocks;
constexpr ProductId kTdRefstore = kTdMemory;
constexpr ProductId kTdAdmission = kTdAnchorPass;

// Frames of look-ahead P9 reads from P7 at film depth (the declared lead; the effective lead is
// capped by the lane lead of the graph).
constexpr uint8_t kMaxCameraLead = 2;
// P7's block section (CameraLink CRD4, link/CameraRecordPool.h): one record block per 2^kCameraRecordBlockShift source px. This is the camera
// fit's block size: the fit runs on the 16-px source-block grid (link/FieldCopy.h kSourceBlockPx; an ahead field fitted on a finer native
// cell grid is regridded to it before the record is stored: link/AheadFlow.h RegridToConsumerGrid, link/CameraFitWorker.cpp), so no stored
// record has more than one block per 16 x 16 px. CameraRecordPool.h static_asserts both constants against the codec.
constexpr uint8_t kCameraRecordBlockShift = 4;
constexpr uint16_t kP7BlockBytesPerCell = 20;   // label 1 + resX/resY/modelX/modelY 4 x 4 + objectId 1 + tinyMover 1 + excluded 1

enum class Backend : uint8_t { Ofa, GpuCompute, Cpu, RenderOnly };
enum class Tier : uint8_t { T0, T1, T2 };
// Transient (SA1): a temporary that lives only inside one render scope (the shared scratch arena,
// GpuAllocator.h). It is not a ring product: it has no ring, no lane grant and no governor user of
// its own; its bytes are counted only through the arena user (kUserScratchArena).
enum class Residency : uint8_t { Vram, SystemRam, Transient };
enum class Variants : uint8_t { Identical, NonIdentical };

inline const char* Token(Backend b)
{
    switch (b) {
    case Backend::Ofa: return "ofa";
    case Backend::GpuCompute: return "compute";
    case Backend::Cpu: return "cpu";
    case Backend::RenderOnly: return "render";
    }
    return "?";
}

inline const char* Token(Tier t)
{
    switch (t) {
    case Tier::T0: return "T0";
    case Tier::T1: return "T1";
    case Tier::T2: return "T2";
    }
    return "?";
}

struct Dims {
    uint32_t width = 0;
    uint32_t height = 0;
};

inline bool operator==(const Dims& a, const Dims& b) { return a.width == b.width && a.height == b.height; }
inline bool operator!=(const Dims& a, const Dims& b) { return !(a == b); }

// bytes = fixed + sum over terms of ceil(w / 2^shift) * ceil(h / 2^shift) * bytesPerCell.
// shift 0 is full resolution.
struct SizeTerm {
    uint8_t shift = 0;
    uint16_t bytesPerCell = 0;
};

struct SizeRule {
    uint32_t fixedBytes = 0;
    uint8_t termCount = 0;
    std::array<SizeTerm, 3> terms{};
};

inline uint64_t CellsAt(Dims d, uint8_t shift)
{
    const uint64_t div = uint64_t(1) << shift;
    return ((uint64_t(d.width) + div - 1) / div) * ((uint64_t(d.height) + div - 1) / div);
}

inline uint64_t BytesOf(const SizeRule& r, Dims d)
{
    uint64_t total = r.fixedBytes;
    const size_t n = r.termCount < r.terms.size() ? size_t(r.termCount) : r.terms.size();
    for (size_t i = 0; i < n; ++i)
        total += CellsAt(d, r.terms[i].shift) * r.terms[i].bytesPerCell;
    return total;
}

// A full-resolution plane made per frame (never system RAM, doc 21 item 3).
inline bool IsFullResPerFrame(const SizeRule& r)
{
    const size_t n = r.termCount < r.terms.size() ? size_t(r.termCount) : r.terms.size();
    for (size_t i = 0; i < n; ++i)
        if (r.terms[i].shift == 0 && r.terms[i].bytesPerCell != 0)
            return true;
    return false;
}

struct InputRef {
    ProductId product = kNoProduct;
    uint8_t lag = 0;   // frames back: 0 = the same source frame, 1 = the previous one
    // Frames AHEAD (N+lead): a look-ahead read of a product the queue has already analysed. An input
    // has a lag OR a lead, never both. A lead edge is not a lag-0 edge (no cycle check, no topological
    // constraint). The product that reads a lead must declare shortQueueSubstitute.
    //
    // Seal rule (K1, W1-SKG): the seal validates a LEAD ancestor N+k as Published (or Sealed / Live) with the
    // ancestor's honoured stamp == StampOf(N+k) under the ancestor's own reads; it need not be Sealed: frame N+k
    // has not reached its own seal yet (ProductSlots.h SlotTable::Check; needs SlotTable::SetStampSource).
    // Residual risk (documented, visible through the counters): N+k may still be rejected at its own seal later.
    uint8_t lead = 0;
};

// The seam limits (W1-SKG, doc 72 section 5.2): raised from 4 and 6 so a product can name every product it
// reads as an ancestor (td.blocks ~14 inputs) and an adaptive consumer can read td.maps + P3r. Every fixed array
// that depends on them is sized from these (Node::inputs, LaneInputs, LaneJobContext::inputData,
// VpAncestry::kMaxAncestors, ConsumerDecl::consumes, the missing-input bit mask). Cost: 64 B per Node/decl,
// 384 B per slot header pair; nothing per frame beyond the header copy of a live fill.
constexpr size_t kMaxInputs = 16;
constexpr uint8_t kHistoryFixed = 0xFF;   // ProductDecl::historyFloor: the history is not governed
constexpr uint8_t kMaxSealLag = 8;        // ProductDecl::sealLag: the deepest final seal (frames behind the render)

struct ProductDecl {
    ProductId id = kNoProduct;
    const char* token = "";
    const char* name = "";
    uint8_t inputCount = 0;
    std::array<InputRef, kMaxInputs> inputs{};
    bool sourceFrame = false;                 // reads the source frame itself
    VpIndicator::CounterMask settings = 0;    // settings domains (kSettings* bits)
    VpIndicator::CounterMask reads = 0;       // every counter its validity honours (includes settings)
    // Counters that must be equal across its temporal (lag > 0) inputs: a pair spanning a change of
    // one of these is invalid ("reset" policy). 0 = no span rule.
    VpIndicator::CounterMask spanMask = 0;
    Backend backend = Backend::Cpu;
    uint8_t history = 0;                      // previous frames kept by the product itself
    SizeRule size;
    Tier tier = Tier::T0;
    Residency residency = Residency::Vram;    // preferred; CardProfile.h applies the system-RAM rules
    Variants variants = Variants::Identical;  // of its in-render fallback (B4 fallback rules)
    bool rebasedPlane = false;                // sized on the re-based plane: an axis change rebuilds
    bool rarelyTouched = false;               // read rarely: may live in system RAM (doc 21 item 3)
    ProductId noOfaSubstitute = kNoProduct;   // used instead on cards without an optical-flow engine
    // Used instead when the queue cannot supply the declared lead (lane lead 0: Competitive mode or
    // queue depth 0). It is a NON-identical, visibly reduced mode ("camera: causal (queue short)"),
    // never a silent one: the graph lists it in Graph::ReducedNodes().
    ProductId shortQueueSubstitute = kNoProduct;
    // A declared form for a live fill with an input missing (e.g. no previous frame after a reset).
    // Without it such a fill is refused: the product is unavailable for that frame (visible).
    bool missingInputForm = false;
    float refRenderMs = 0.0f;                 // estimated in-render cost on the reference card, 1080p
    // The SizeRule is a planning figure (a plane whose runtime geometry is not a plain shift of the source, e.g.
    // chroma): the allocator's layout uses the ACTUAL plane dims and TierInput::actual carries its bytes.
    bool planningSize = false;
    // A RenderOnly VIEW of data that exists before the render and is readable from the lane as well (the source ring's
    // unpacked planes, owned by the queue / early upload): it has no lane of its own, but it never moves a lane reader
    // into the render (VramGovernor's InputInRender rule skips it).
    bool laneVisible = false;
    // Ordered chain (W1-SKG, doc 72 section 5.3): the product reads ITSELF at lag >= 1 (td.blocks at lag 1), so its
    // lane jobs run in frame order: job N starts only after job N-1 finished (the runner is sequential per
    // product). A job whose predecessor never published (chain start, a late/abandoned job, a skipped range)
    // runs in its declared reduced form (carry-forward): it publishes with Header::chainReduced, the seal accepts
    // the empty self ancestor and the counters show it. Never skipped silently. Requires a self input at lag >= 1
    // and a lane backend (Registry::Validate).
    bool orderedChain = false;
    // Budget-governed history (W1-SKG, doc 72 section 5.4; owner 2026-11-07: tiers are budget-driven): `history`
    // is the FULL depth the product wants; it may run with any depth down to historyFloor when the VRAM governor
    // (PlanTiers) cannot fit the full depth. A reduced depth is visible (status line + Graph::HistoryReducedNodes)
    // and is a NON-identical reduced mode: the product's own code must handle a shorter history (it reads
    // Node::history at run time). kHistoryFixed = not governed (today's behaviour). A consumer's or reader's lag
    // always wins: the depth never drops below the largest lag anything reads the product at.
    uint8_t historyFloor = kHistoryFixed;
    // One persistent store (W1-RES, doc 72): the product declares history 0 and is not self-reading, yet keeps ONE
    // buffer that readers read at lag 1 (the store is rewritten in place by the producer after the readers of the
    // previous frame are done). Its depth stays max(0, largest lag read) as for any product. It is never governed
    // (no historyFloor: shedding the single store would drop the product, not reduce it). Registry::Validate: history
    // 0, no historyFloor, no self input, and every reader reads it at lag 0 or 1 (no deeper lag, no look-ahead).
    // BuildGraph sizes it as a PING-PONG store, whatever render-ahead R and lane lead L are: ring = 2 buffers, live pool = 0
    // (lane-only: there is no live fill; an absent frame is Unavailable and the reader runs its own visible fallback). The
    // producer's job for frame N+1 reuses the slot of frame N-1 and waits (counted, SlotCounters::writeWaitPinned) while a
    // lag-1 reader still pins it. Its VRAM figure is 2x the store, not a ring.
    bool singletonStore = false;
    // HELD STATE (wave S2 audit): a record the writer (outside the lane's frame loop, e.g. the source-resolution worker) publishes on its
    // own evaluations and every reader takes as the latest SEALED one: a lag >= 1 read, never lag 0 and never a look-ahead. There is no
    // live fill, so BuildGraph gives it NO live pool (livePool 0, like singletonStore) and an absent record is Unavailable for that frame:
    // the reader runs its own visible fallback. Registry::Validate rejects a lag-0 or lead read of a held-state product in a product's inputs,
    // BuildGraph the same in a consumer's reads (visible reason). Set on P14 source identity and P14g source geometry (every reader of both
    // is a lag-1 held read in the catalog; a test pins it).
    bool heldState = false;
    // SEAL LAG (B3 X1): frame N of the product gets its FINAL seal at render start of N + sealLag (0 = today: sealed at N).
    // Each frame is one of: AHEAD (its lane result was accepted on time, at N), LIVE-FILLED (made by the render's live fill at
    // the final seal), LATE (a lane result accepted at the final seal N + sealLag: published after N, or published by N but not
    // acceptable then because a lead ancestor N + k was not sealed yet; a product with sealLag >= a lead is never AHEAD) or
    // ABSENT (none of these: unavailable, or a resync after N made the late result invalid). Between N and the final seal the frame is
    // PENDING (SealOutcome::Pending): absent for every reader at N.
    // ON-TIME-OR-ABSENT: a product reading a lagged input gets it on time (accepted at its own seal) or absent (its declared
    // missing-input form, or unavailable); the lag is NEVER inherited (BuildGraph keeps every reader's own sealLag).
    // Lead read: with sealLag >= a lead, the lead ancestor N+k is SEALED by the final seal (render-valid), so a lead read of
    // an ordered chain is a normal sealed read (no warning, no K1 residual risk). Such a reader runs with its full declared
    // lead or its short-queue substitute (no partial lead: the mode follows the declared lead).
    // Competitive mode (lane lead 0) forces 0; a deterministic run seals only at the final seal (SlotTable::SetDeterministicSeal).
    // Registry::Validate: <= kMaxSealLag, a lane backend, not an ordered chain / single store / held state, no single-store input.
    uint8_t sealLag = 0;
    // P13-DECL (TD reserve item 2, core/RingContract.h): a KEYED ring contract. DECLARATION ONLY (the source ring today is views of the
    // queued frames, 0 bytes; nothing reads this field). Default: not keyed.
    KeyedRingContract ring;
    // Set by detail::AddInput/AddLead when a declaration named more than kMaxInputs reads: the extra read was NOT
    // recorded. Registry::Validate rejects the declaration with a plain reason (fail closed, visible; Release has no
    // assert).
    bool overflow = false;
};

// The input's frame for a reader at frame `seq`: seq - lag, or seq + lead. False when seq - lag would be negative.
inline bool InputSeq(const InputRef& in, uint64_t seq, uint64_t* out)
{
    if (in.lead > 0) {
        *out = seq + in.lead;
        return true;
    }
    if (seq < in.lag)
        return false;
    *out = seq - in.lag;
    return true;
}

// The real tile geometry of the source-resolution monitor (SourceResolutionMonitor.h: kTile, kMaxTiles, ring[2]):
// kMaxTiles tiles of kTile x kTile f32 samples per readback buffer, two buffers. Fixed, independent of the frame size.
constexpr uint32_t kMonitorTileEdge = 256;
constexpr uint32_t kMonitorMaxTiles = 16;
constexpr uint32_t kMonitorRingBuffers = 2;
constexpr uint32_t kMonitorBufferBytes = kMonitorMaxTiles * kMonitorTileEdge * kMonitorTileEdge * 4u;   // 4 194 304
constexpr uint32_t kMonitorRingBytes = kMonitorBufferBytes * kMonitorRingBuffers;                        // 8 388 608 (8.4 MB)

// Products declared outside FirstProducts by their owning module (dense ids appended at plan time) keep a registered
// token here so every reader names the same node.
//   grain.split  the shared grain product (grain-free picture + grain layer of the decoded source, computed once, early).
//                Owner and declaration: input.source_analysis/regions (RegionEvidence::AppendProducts, GrainProduct; the
//                one read API is RegionEvidence::GrainView). Implementation: repair.grain_split (GrainSplit::Compute on the
//                CPU, the GrainSplit::Gpu::Splitter passes on the GPU). Readers: region block stats, repair.temporal_detail,
//                scaling.chroma_upscale (CfL grain guard), camera-model grain map, grain-safe contrast recovery.
constexpr const char* kTokenGrainSplit = "grain.split";

namespace detail {

inline ProductDecl Make(ProductId id, const char* token, const char* name, Backend backend, uint8_t history,
                        Tier tier, VpIndicator::CounterMask reads,
                        VpIndicator::CounterMask settings)
{
    ProductDecl d;
    d.id = id;
    d.token = token;
    d.name = name;
    d.backend = backend;
    d.history = history;
    d.tier = tier;
    d.reads = reads | settings;
    d.settings = settings;
    return d;
}

inline void AddInput(ProductDecl& d, ProductId p, uint8_t lag)
{
    assert(d.inputCount < kMaxInputs);   // a declaration never silently drops a read (debug); Release: see below
    if (d.inputCount < kMaxInputs) {
        d.inputs[d.inputCount].product = p;
        d.inputs[d.inputCount].lag = lag;
        d.inputs[d.inputCount].lead = 0;
        ++d.inputCount;
    } else {
        d.overflow = true;   // Registry::Validate rejects the declaration: never a silently dropped read
    }
}

// A look-ahead input: `lead` frames ahead (lag stays 0).
inline void AddLead(ProductDecl& d, ProductId p, uint8_t lead)
{
    assert(d.inputCount < kMaxInputs);
    if (d.inputCount < kMaxInputs) {
        d.inputs[d.inputCount].product = p;
        d.inputs[d.inputCount].lag = 0;
        d.inputs[d.inputCount].lead = lead;
        ++d.inputCount;
    } else {
        d.overflow = true;
    }
}

inline void AddTerm(ProductDecl& d, uint8_t shift, uint16_t bytesPerCell)
{
    if (d.size.termCount < d.size.terms.size()) {
        d.size.terms[d.size.termCount].shift = shift;
        d.size.terms[d.size.termCount].bytesPerCell = bytesPerCell;
        ++d.size.termCount;
    }
}

} // namespace detail

// A LEAD read of an ORDERED-CHAIN product (a reader of N+k whose target reads itself at lag >= 1). WARNING level, never a reject: the chain
// target runs at most one frame ahead of its seal (a chain job pins only a render-valid predecessor), so the target of N+k is not Published
// when the reader of N is sealed; the seal falls to the reader's live fill, i.e. the reader live-fills its reduced form (visible, counted).
// Registry::Validate reports it through its optional `warning` out, BuildGraph keeps the EFFECTIVE reads in Graph::leadChainReads (a reader
// that resolved to its short-queue substitute has no lead), and the analysis lane shows both (status line + Fallbacks entry).
// Design options for the removal (S2 / reset 2) are in core/README.md ("Lead reads of an ordered chain").
constexpr const char* kLeadChainWarning = "lead read of an ordered chain: reader live-fills its reduced form";
struct LeadChainRead {
    ProductId reader = kNoProduct;
    ProductId chain = kNoProduct;
    uint8_t lead = 0;   // the largest lead the reader reads the chain at
};

// The registry: products indexed by their id (dense 0..n-1).
class Registry {
public:
    Registry() = default;
    explicit Registry(std::vector<ProductDecl> decls) : decls_(std::move(decls)) {}

    size_t Size() const { return decls_.size(); }   // id span: declared products plus absent slots of reserved ids
    size_t ReservedAbsent() const
    {
        size_t n = 0;
        for (size_t i = 0; i < decls_.size(); ++i)
            n += decls_[i].id == kNoProduct && IsReservedProduct(ProductId(i)) ? 1u : 0u;
        return n;
    }
    bool Has(ProductId id) const { return id < decls_.size() && decls_[id].id == id; }
    const ProductDecl& Get(ProductId id) const { return decls_[id]; }
    const std::vector<ProductDecl>& All() const { return decls_; }

    // Ids dense and in place, inputs and substitutes known, at most one lag-0 path per pair (no
    // lag-0 cycle: the seal runs in topological order over lag-0 edges). Returns false with a
    // plain reason on the first problem.
    // `warning` (optional): cleared at the start and, when the registry is valid, set to LeadChainWarningText of the declared lead reads of
    // ordered chains ("" = none). A warning never makes the registry invalid.
    bool Validate(const char** reason = nullptr, std::string* warning = nullptr) const
    {
        if (warning)
            warning->clear();
        auto fail = [reason](const char* why) {
            if (reason)
                *reason = why;
            return false;
        };
        for (size_t i = 0; i < decls_.size(); ++i) {
            const ProductDecl& d = decls_[i];
            if (d.id == kNoProduct && IsReservedProduct(ProductId(i)))
                continue;   // an absent slot of a reserved id: no declaration, no reads, nothing to check
            if (IsReservedProduct(ProductId(i)))
                return fail("a declaration sits at a reserved product id (remove the id from kReservedProductIds when its product lands)");
            if (d.id != i)
                return fail("product ids are not dense");
            if (d.inputCount > kMaxInputs || d.overflow)
                return fail("a product declares more inputs than the seam allows (an extra read was dropped)");
            bool hasLead = false;
            for (size_t k = 0; k < d.inputCount; ++k) {
                const InputRef& in = d.inputs[k];
                if (!Has(in.product))
                    return fail("unknown input product");
                if (in.lead > 0) {
                    hasLead = true;
                    if (in.product == d.id)
                        return fail("product reads itself at a lead");
                    if (in.lag != 0)
                        return fail("an input has a lag or a lead, not both");
                } else if (in.lag == 0 && in.product == d.id) {
                    return fail("product reads itself at lag 0");
                }
            }
            if (hasLead && d.shortQueueSubstitute == kNoProduct)
                return fail("a look-ahead product needs a short-queue substitute");
            if (d.orderedChain) {
                bool selfLag = false;
                for (size_t k = 0; k < d.inputCount; ++k)
                    selfLag = selfLag || (d.inputs[k].product == d.id && d.inputs[k].lag > 0 && d.inputs[k].lead == 0);
                if (!selfLag)
                    return fail("an ordered chain product needs a self input at lag >= 1");
                if (d.backend == Backend::RenderOnly)
                    return fail("an ordered chain product needs a lane backend");
                if (!d.missingInputForm)
                    return fail("an ordered chain product needs a missing-input form (the chain start and gaps run reduced)");
            }
            if (d.sealLag > 0) {
                if (d.sealLag > kMaxSealLag)
                    return fail("a seal lag deeper than the limit (8 frames)");
                if (d.backend == Backend::RenderOnly)
                    return fail("a lagged-seal product needs a lane backend");
                if (d.orderedChain || d.singletonStore || d.heldState)
                    return fail("an ordered chain, single-store or held-state product has no seal lag");
                for (size_t k = 0; k < d.inputCount; ++k)
                    if (decls_[d.inputs[k].product].singletonStore)
                        return fail("a lagged-seal product does not read a single-store product (its buffer is rewritten before the final seal)");
            }
            if (d.historyFloor != kHistoryFixed && d.historyFloor > d.history)
                return fail("history floor above the full history");
            if (d.heldState && d.backend == Backend::RenderOnly)
                return fail("a held-state product needs a lane backend (it has no live fill)");
            if (d.singletonStore) {
                if (d.history != 0)
                    return fail("a single-store product declares history 0");
                if (d.historyFloor != kHistoryFixed)
                    return fail("a single-store product is not governed (no history floor)");
                if (d.backend == Backend::RenderOnly)
                    return fail("a single-store product needs a lane backend (it has no live fill)");
                for (size_t k = 0; k < d.inputCount; ++k)
                    if (d.inputs[k].product == d.id)
                        return fail("a single-store product does not read itself");
            }
            if (d.shortQueueSubstitute != kNoProduct) {
                if (!Has(d.shortQueueSubstitute) || d.shortQueueSubstitute == d.id)
                    return fail("bad short-queue substitute");
                const ProductDecl& sub = decls_[d.shortQueueSubstitute];
                for (size_t k = 0; k < sub.inputCount; ++k) {
                    if (sub.inputs[k].lead > 0)
                        return fail("short-queue substitute has a look-ahead input");
                    if (sub.inputs[k].product == d.id)
                        return fail("short-queue substitute reads the product it replaces");
                }
            }
            if (d.noOfaSubstitute != kNoProduct) {
                if (!Has(d.noOfaSubstitute) || d.backend != Backend::Ofa)
                    return fail("bad optical-flow substitute");
                if (decls_[d.noOfaSubstitute].backend == Backend::Ofa)
                    return fail("optical-flow substitute needs the engine");
            }
        }
        // A single-store product is a two-buffer ping-pong: its readers read it at lag 0 or 1 only (the slot of frame N-2 is
        // already the one the producer rewrites for frame N).
        for (const ProductDecl& d : decls_)
            for (size_t k = 0; k < d.inputCount; ++k) {
                const InputRef& in = d.inputs[k];
                if (decls_[in.product].singletonStore && (in.lag > 1 || in.lead > 0))
                    return fail("a single-store product is read at lag 0 or 1 only (no deeper lag, no look-ahead)");
            }
        // A held-state product is read at lag >= 1 only: the latest sealed record, never the frame's own and never a look-ahead.
        for (const ProductDecl& d : decls_)
            for (size_t k = 0; k < d.inputCount; ++k) {
                const InputRef& in = d.inputs[k];
                if (decls_[in.product].heldState && (in.lag == 0 || in.lead > 0))
                    return fail("a held-state product is read at lag >= 1 only (no lag-0 read, no look-ahead)");
            }
        // Look-ahead edges: no chains (the target has no lead inputs itself) and no loops (the target
        // cannot reach the reader through ANY edge, lag, lag 0 or lead): a frame-ahead read must end at
        // a product made from the source alone.
        for (const ProductDecl& d : decls_)
            for (size_t k = 0; k < d.inputCount; ++k) {
                if (d.inputs[k].lead == 0)
                    continue;
                const ProductDecl& target = decls_[d.inputs[k].product];
                for (size_t j = 0; j < target.inputCount; ++j)
                    if (target.inputs[j].lead > 0)
                        return fail("a look-ahead input names a product that itself looks ahead");
                std::vector<char> seen(decls_.size(), 0);
                std::vector<ProductId> stack(1, target.id);
                seen[target.id] = 1;
                while (!stack.empty()) {
                    const ProductId p = stack.back();
                    stack.pop_back();
                    if (p == d.id)
                        return fail("a look-ahead input closes a loop");
                    for (size_t j = 0; j < decls_[p].inputCount; ++j) {
                        const ProductId q = decls_[p].inputs[j].product;
                        if (!seen[q]) {
                            seen[q] = 1;
                            stack.push_back(q);
                        }
                    }
                }
            }
        // Lag-0 cycle check (Kahn).
        std::vector<int> indeg(decls_.size(), 0);
        for (const ProductDecl& d : decls_)
            for (size_t k = 0; k < d.inputCount; ++k)
                if (d.inputs[k].lag == 0 && d.inputs[k].lead == 0)
                    ++indeg[d.id];
        std::vector<ProductId> ready;
        for (size_t i = 0; i < decls_.size(); ++i)
            if (indeg[i] == 0)
                ready.push_back(ProductId(i));
        size_t done = 0;
        while (!ready.empty()) {
            const ProductId p = ready.back();
            ready.pop_back();
            ++done;
            for (const ProductDecl& d : decls_)
                for (size_t k = 0; k < d.inputCount; ++k)
                    if (d.inputs[k].lag == 0 && d.inputs[k].lead == 0 && d.inputs[k].product == p
                        && --indeg[d.id] == 0)
                        ready.push_back(d.id);
        }
        if (done != decls_.size())
            return fail("lag-0 cycle between products");
        if (reason)
            *reason = "";
        if (warning)
            *warning = LeadChainWarningText(LeadChainReads());
        return true;
    }

    // The DECLARED lead reads of ordered chains: one entry per (reader, chain) with the largest lead, in id order. Declaration level (the
    // lane lead may cap it to 0 at run time: BuildGraph's Graph::leadChainReads is the effective set).
    std::vector<LeadChainRead> LeadChainReads() const
    {
        std::vector<LeadChainRead> out;
        for (const ProductDecl& d : decls_) {
            const size_t n = d.inputCount < kMaxInputs ? size_t(d.inputCount) : kMaxInputs;
            for (size_t k = 0; k < n; ++k) {
                const InputRef& in = d.inputs[k];
                if (in.lead == 0 || !Has(in.product) || !decls_[in.product].orderedChain)
                    continue;
                if (d.sealLag >= in.lead)
                    continue;   // a lagged final seal reads the chain frame SEALED: not a warning
                bool known = false;
                for (LeadChainRead& r : out)
                    if (r.reader == d.id && r.chain == in.product) {
                        known = true;
                        if (in.lead > r.lead)
                            r.lead = in.lead;
                    }
                if (!known) {
                    LeadChainRead r;
                    r.reader = d.id;
                    r.chain = in.product;
                    r.lead = in.lead;
                    out.push_back(r);
                }
            }
        }
        return out;
    }

    // "<reader> -> <chain> (lead 2): lead read of an ordered chain: reader live-fills its reduced form" (entries joined by
    // "; "); "" when there are none (the catalog has none since 15d J5).
    std::string LeadChainWarningText(const std::vector<LeadChainRead>& reads) const
    {
        std::string text;
        for (const LeadChainRead& r : reads) {
            if (!Has(r.reader) || !Has(r.chain))
                continue;
            text += (text.empty() ? "" : "; ") + std::string(decls_[r.reader].token) + " -> " + decls_[r.chain].token + " (lead "
                    + std::to_string(unsigned(r.lead)) + "): " + kLeadChainWarning;
        }
        return text;
    }

private:
    std::vector<ProductDecl> decls_;
};

// The first products (B9) with their declarations.
inline Registry FirstProducts()
{
    using detail::AddInput;
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    const CounterMask fullOnly = Bit(kFull);
    const CounterMask content = Bit(kFull) | Bit(kContinuity);
    std::vector<ProductDecl> d;

    // P0: per-axis factor, kernel and fade (R4a: made on the render thread).
    ProductDecl p0 = Make(kP0RebaseDecision, "p0_rebase_decision", "re-base decision", Backend::RenderOnly, 1,
                          Tier::T0, fullOnly | Bit(kRebaseH) | Bit(kRebaseV), Bit(kSettingsRebase));
    p0.sourceFrame = true;
    p0.size.fixedBytes = 256;
    p0.refRenderMs = 0.01f;
    d.push_back(p0);

    // P1: half luma R16 (2 B/px) + engine8 half (1 B/px) = 3 B/half-px;
    //     quarter luma R16 (2 B/px) + engine8 quarter (1 B/px) = 3 B/quarter-px (A4 SystemRam, A5 engine views).
    ProductDecl p1 = Make(kP1HalfLuma, "p1_half_luma", "half luma", Backend::Cpu, 1, Tier::T0, fullOnly, 0);
    p1.sourceFrame = true;
    p1.residency = Residency::SystemRam;
    AddTerm(p1, 1, 3);
    AddTerm(p1, 2, 3);
    p1.refRenderMs = 0.6f;
    d.push_back(p1);

    // P2: vector-engine pair (forward + backward + cost + global) on the 4x4 grid of half luma.
    // Its CPU form (AcquireForm::Cpu) = the pair identity + the global (motion/estimation/P2PairRecord.h), served by the owner fill in P2CpuForm.h;
    // S10J B-4: while the camera fit consumes the pair stream, MotionAheadProducer also retains one shared P1-derived 8-bit engine-luma
    // plane per frame on MotionAhead::Flow (lumaFrom / lumaTo, shared across consecutive pairs) for R3 photometric refinement, declared below.
    ProductDecl p2 = Make(kP2VectorPair, "p2_vector_pair", "vector-engine pair", Backend::Ofa, 1, Tier::T0, content,
                          Bit(kSettingsMotion));
    AddInput(p2, kP1HalfLuma, 0);
    AddInput(p2, kP1HalfLuma, 1);
    // Per 8x8 source cell: two directions x (2 x int16 flow + cost byte). Declaration truth E3 (doc 97): the 8 px cell holds only without
    // search halvings; at 4K with dejudder_low_res the engine input is quarter size and a cell covers 16 source px
    // (MotionAheadProducer.cpp, DejudderPolicy.h), so this term over-states that case 4x (sizing unchanged, B3-Z Z-DECL note).
    // S10J B-4: per-frame 8-bit engine-luma plane (1 B/px at half-res upper bound; 1/4-res at 4K lowRes) retained on Flow for camera R3.
    AddTerm(p2, 3, 10);
    AddTerm(p2, 1, 1);
    p2.size.fixedBytes = 64;
    p2.spanMask = content;
    p2.variants = Variants::NonIdentical;   // render-time fallback is the medium preset
    p2.noOfaSubstitute = kP2mMatcherPair;
    p2.refRenderMs = 11.0f;
    d.push_back(p2);

    // P2m: the matcher pair, the motion product without an optical-flow engine.
    ProductDecl p2m = Make(kP2mMatcherPair, "p2m_matcher_pair", "matcher pair", Backend::GpuCompute, 1, Tier::T0,
                           content, Bit(kSettingsMotion));
    AddInput(p2m, kP1HalfLuma, 0);
    AddInput(p2m, kP1HalfLuma, 1);
    AddTerm(p2m, 3, 10);
    p2m.size.fixedBytes = 64;
    p2m.spanMask = content;
    p2m.refRenderMs = 6.0f;
    d.push_back(p2m);

    // P3: analysis motion field (+ grain error, occlusion). Declaration truth E1 (doc 97): the field is ONE texel per 16x16 source block
    // (matcher/DejudderWarp.cpp blocksX = half / 8, VectorEngine.cpp FieldOf blockSize 16); only the SubField is 8x8 and it is off by
    // default. The term below sizes 8x8 cells, so the VRAM declaration over-states P3 by 4x; the sizing (shift 4) changes with the
    // lane P3 entries (B3-Z Z1/Z3), not in this flags-only step. Texels are rgba16F in source px (E2, VectorEngineInterface.h).
    ProductDecl p3 = Make(kP3AnalysisField, "p3_analysis_field", "analysis motion field", Backend::GpuCompute, 1,
                          Tier::T0, content, Bit(kSettingsMotion) | Bit(kSettingsAnalysis));
    AddInput(p3, kP1HalfLuma, 0);
    AddInput(p3, kP1HalfLuma, 1);
    AddInput(p3, kP2VectorPair, 0);
    AddTerm(p3, 3, 16);
    p3.spanMask = content;
    p3.refRenderMs = 2.5f;
    d.push_back(p3);

    // P4: single-frame source stats only (rect, histogram, APL/percentiles, LED cells, HDR veto, grain; U7 derives cut/fade/flash from two P4 records).
    // Field list (doc 51 section 3), system RAM, 8-16 KB: 1024-bin histogram (4 KB), APL/p1/p50/p99, peak (picture only), LED 32x18 cells, HDR veto grid, active rect, 8x8 grain.
    ProductDecl p4 = Make(kP4SourceStats, "p4_source_stats", "source stats", Backend::Cpu, 1, Tier::T0, fullOnly,
                          Bit(kSettingsAnalysis));
    AddInput(p4, kP1HalfLuma, 0);
    // today's producer layout (VpLaneProducts::kStatsBytes; v2 adds the 32x18 cell means, 6472 bytes used); 16384 when SA3 adds the HDR grid
    p4.size.fixedBytes = 8192;
    p4.residency = Residency::SystemRam;
    p4.missingInputForm = true;   // stats of a frame need no history to start
    p4.refRenderMs = 0.4f;
    d.push_back(p4);

    // P5: monitor tiles (64x64 tiles, 32 bytes each), async readback.
    ProductDecl p5 = Make(kP5MonitorTiles, "p5_monitor_tiles", "monitor tiles", Backend::GpuCompute, 1, Tier::T1,
                          fullOnly, Bit(kSettingsAnalysis));
    p5.sourceFrame = true;
    // The REAL tile geometry (doc 51: not 64x64 x 32 B): kMonitorMaxTiles tiles of kMonitorTileEdge^2 f32 per readback
    // buffer, fixed. One slot = one buffer (4.2 MB); the monitor itself holds kMonitorRingBuffers of them (8.4 MB) and
    // the graph's ring multiplies this per-buffer figure (an upper bound, not a free-standing 8.4 MB).
    p5.size.fixedBytes = kMonitorBufferBytes;
    p5.refRenderMs = 0.5f;
    d.push_back(p5);

    // P6: entrance output of N+1 (RGBA16F on the re-based plane), dropped first.
    ProductDecl p6 = Make(kP6EntranceAhead, "p6_entrance_ahead", "entrance output ahead", Backend::GpuCompute, 1,
                          Tier::T1, content | Bit(kRebaseH) | Bit(kRebaseV),
                          Bit(kSettingsRebase) | Bit(kSettingsAnalysis));
    p6.sourceFrame = true;
    AddInput(p6, kP0RebaseDecision, 0);
    AddInput(p6, kP3AnalysisField, 0);
    AddTerm(p6, 0, 8);
    p6.rebasedPlane = true;
    p6.refRenderMs = 1.5f;
    d.push_back(p6);

    return Registry(std::move(d));
}

// The camera products (P7..P9), appended after the first products. Their ids are the enum values
// above, so they must be appended onto exactly the first products (Registry::Validate rejects a
// registry whose ids are not dense).
inline void AppendCameraProducts(std::vector<ProductDecl>& decls)
{
    using detail::AddInput;
    using detail::AddLead;
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    const CounterMask content = Bit(kFull) | Bit(kContinuity);

    // P7: the per-frame global camera fit; its own previous frame seeds the temporal fit (history 1).
    // W3 contract: no self-lag input edge is declared; history = 1 is the authoritative retention requirement for ring sizing and consumers (P9 shortQueueSubstitute, kFocusMap lag 1, kGuideDefaultLag).
    // VariantKey{ param0 = 1 } (kAxisParam0): the pair-global sub-record (motion/estimation/global_model/PairGlobalFill.h;
    // CPU PairGlobal POD and GPU 1x1 RGBA16F globalVector/globalSecond view).
    ProductDecl p7 = Make(kP7CameraFit, "p7_camera_fit", "camera fit", Backend::Cpu, 1, Tier::T0, content,
                          Bit(kSettingsMotion));
    // G-A3 (coordinator decision 2026-11-08, camera ahead fit): the fit reads only the UNGUIDED P2 pair, through IVectorEngine::FlowOf,
    // never the lane's P2 / P3 slots (those are fed from the render-time field, so an on-time P7 could never claim before them). P3 is not
    // an ancestor; P2 is not a lane input: P7 records its P2 provenance itself (the FlowOf pair id + the engine's vectors-valid epoch,
    // CameraLink::FieldCopy::p2Epoch), checked at claim, seal and every consumer read (CameraLinkCore / CameraFitWorker).
    AddInput(p7, kP4SourceStats, 0);
    p7.residency = Residency::SystemRam;
    p7.spanMask = content;
    p7.size.fixedBytes = 1024;        // the CRD4 fixed part (620 B) + the block-section header (25 B) + up to 3 objects (94 B each)
    AddTerm(p7, kCameraRecordBlockShift, kP7BlockBytesPerCell);   // the block section: every per-block array of the record (BlockData), 20 B per block
    p7.refRenderMs = 0.5f;
    decls.push_back(p7);

    // P8: the camera/object label field, RGBA32F (16 B) per 16x16 block (all label code uses 32-bit float) plus the LabelConstants header.
    ProductDecl p8 = Make(kP8CameraLabels, "p8_camera_labels", "camera labels", Backend::GpuCompute, 0, Tier::T0,
                          content, 0);
    AddInput(p8, kP7CameraFit, 0);
    // C10 15a K2: P3 is NOT an input of P8. P8 is computed from the P7 record and that record's own fit field (the P2 optical-flow seed
    // copy the fit used). F2: the fit reads only the optical-flow seed and the labels are residuals against that fit, so a P3 (matcher)
    // field would mix two motion sources. CP-A1-D4-CAMLABEL-FIELDCOPY: that field is a DECLARED shared lane product (p7f_camera_fit_field,
    // published with P7 under P7's own stamp), and the product slot IS its storage: P8 declares it as an input and reads the content and the
    // stamp from the slot (stamp checked against P7's; a missing or mismatched product gives no labels, visibly). There is no pool copy of
    // the field any more. The P2 read behind the field is still catalogued as an ExternalView flag.
    AddInput(p8, kCameraFitField, 0);
    AddTerm(p8, 4, 16);
    p8.size.fixedBytes = 256;
    p8.refRenderMs = 0.1f;
    decls.push_back(p8);

    // P9: the smoothed camera, read over +-kMaxCameraLead frames of P7 (non-identical reduced mode:
    // causal P7 when the queue is short).
    ProductDecl p9 = Make(kP9CameraSmoothed, "p9_camera_smoothed", "camera smoothed", Backend::Cpu, 0, Tier::T1,
                          content, Bit(kSettingsMotion));
    AddInput(p9, kP7CameraFit, 0);
    AddLead(p9, kP7CameraFit, kMaxCameraLead);
    p9.residency = Residency::SystemRam;
    p9.variants = Variants::NonIdentical;
    p9.spanMask = content;
    p9.size.fixedBytes = 256;
    p9.shortQueueSubstitute = kP7CameraFit;
    p9.refRenderMs = 0.05f;
    decls.push_back(p9);
}

// P10/P10c (the SA2 declaration, adopted by SA0): the grain split of one plane-component and of the chroma planes.
// v3 (unit 3): the GPU form keeps no full-size intermediate (two half-size rg32f planes + a block grid, arena scratch, same for
// both layouts); the default storage is compact (D2). The declared product sizes below are unchanged by v3.
// `compact` / `compactChroma` are the GRANTED SA2 storage layouts of P10 (luma) and P10c (the chroma planes may be granted
// another storage than luma); `full` is today's (rgba32f split plane 16 B/px + rgba32f per block). Today's full form is
// recorded as kGrainSplitFullBytesPerPixel for the VRAM story (doc 51: 32 B/px with the two planes the GPU port stores;
// the ring of 4 + 3 live made 1.86 GB at 4K).
constexpr uint32_t kGrainSplitFullBytesPerPixel = 32;
inline void AppendGrainSplitProducts(std::vector<ProductDecl>& decls, bool compact, bool compactChroma)
{
    using detail::AddInput;
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    // Single-frame spatial grain split (like P1/P4/P5): a minor continuity slip (dropped frame / timestamp jitter)
    // does not alter frame N's pixels, so only kFull (Reset/Discontinuity/FormatChange) and settings invalidate it.
    const CounterMask fullOnly = Bit(kFull);
    // Same declaration the region-evidence module made privately (token, name, T0: every regional repair depends
    // on it, history 1, reads P4 for the picture rect); only the sizes are the real storage layouts.
    ProductDecl p10 = Make(kP10GrainSplit, kTokenGrainSplit, "grain split (shared)", Backend::GpuCompute, 1,
                           Tier::T0, fullOnly, Bit(kSettingsAnalysis));
    p10.sourceFrame = true;
    AddInput(p10, kP4SourceStats, 0);
    AddInput(p10, kP13SourceRing, 0);   // reads the unpacked source planes through the ring views (re-base P0: SA2)
    AddInput(p10, kRebasedPlanes, 0);   // CF-D D2: a stage > 0 variant reads the re-based planes instead (owner fill, RebasedPlanes.h)
    // Per plane-component. Full: split rgba32f (16 B/px) + blocks rgba32f (16 B per block). Compact: split rg16f +
    // rg16 (8 B/px) + blocks rgba32f (N, e3, e1, e2: 16 B per block). Blocks are declared at the 16 px block edge (shift
    // 4): an upper bound at 8K, where the edge doubles.
    AddTerm(p10, 0, compact ? 8 : 16);
    AddTerm(p10, 4, 16);
    p10.refRenderMs = 1.2f;
    decls.push_back(p10);

    // 15b A1: kP10cGrainSplitChroma is served by repair/grain_split (GrainSplitVariantOwner.h, Acquire owner fill)
    // for chroma planes 1 (Cb) and 2 (Cr); registered alongside kP10GrainSplit by GrainSplitOwnerModule.
    // The chroma owner fill reads no P4 field: its picture/crop comes from the request facts, so no P4 input is declared
    // (luma P10 reads P4 through the shared dispatcher's c.picture; chroma does not). It reads only the P13 source ring.
    ProductDecl c = Make(kP10cGrainSplitChroma, "grain.split.chroma", "grain split (chroma planes)", Backend::GpuCompute,
                         1, Tier::T1, fullOnly, Bit(kSettingsAnalysis));
    c.sourceFrame = true;
    AddInput(c, kP13SourceRing, 0);
    AddInput(c, kRebasedPlanes, 0);     // CF-D D2: the stage > 0 chroma variant
    AddTerm(c, 1, compactChroma ? 16 : 32);   // Cb + Cr planes at half size: 2 x (8 | 16) B/px
    AddTerm(c, 5, 32);                  // block grids at 16 px of those planes: 2 x 16 B per block (both layouts)
    c.refRenderMs = 0.6f;
    c.planningSize = true;
    decls.push_back(c);
}

inline void AppendGrainSplitProducts(std::vector<ProductDecl>& decls, bool compact = false)
{
    AppendGrainSplitProducts(decls, compact, compact);
}

// P11 (region block statistics) and P12 (light level), with the reserved E1/E2/E3 band energies and WP2 per-block terms.
inline void AppendRegionProducts(std::vector<ProductDecl>& decls)
{
    using detail::AddInput;
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    // P11 is purely single-frame spatial (zero temporal state), and P12 keys its optional seq-1 one-pole history
    // strictly on (epoch, seq - 1) in LightLevelKernel (never on kContinuity), so rejecting ahead-published slots
    // on a minor kContinuity slip only forces duplicate DispatchLive U4/U9 recomputation. Keep Bit(kFull) + settings.
    const CounterMask fullOnly = Bit(kFull);

    // 6 x rgba32f per block (5 stats + aux) = 96 B at the 16 px block edge (an upper bound for the larger blocks of
    // 4K/8K: 0.8 MB at 4K with B = 32). E1/E2/E3 band energies live in re_s2 (e1, e2, e3, off_lap) and N in re_s4.w,
    // populated from P10's blocks term in both Compact and Full storage modes (15c C3).
    ProductDecl p11 = Make(kP11RegionBlockStats, "region_block_stats", "region block statistics", Backend::GpuCompute, 1,
                           Tier::T0, fullOnly, Bit(kSettingsAnalysis) | Bit(kSettingsMotion) | Bit(kSettingsOutput));
    p11.sourceFrame = true;
    AddInput(p11, kP10GrainSplit, 0);
    AddInput(p11, kP4SourceStats, 0);
    AddInput(p11, kP13SourceRing, 0);
    AddInput(p11, kRebasedPlanes, 0);   // CF-D D2: the stage > 0 variant (and the RGB luma-equivalent tap reads the offered frame)
    AddTerm(p11, 4, 96);
    p11.missingInputForm = true;
    p11.refRenderMs = 0.35f;
    decls.push_back(p11);

    // P12: the perceptual light-level LUT (16 KB) + a per-block value (rgba16f: J_surround/J_local/V/conf, WP2 reserved).
    ProductDecl p12 = Make(kP12LightLevel, "p12_light_level", "light level", Backend::GpuCompute, 1, Tier::T1,
                           fullOnly, Bit(kSettingsAnalysis) | Bit(kSettingsOutput));
    AddInput(p12, kP11RegionBlockStats, 0);
    p12.size.fixedBytes = 16384;
    AddTerm(p12, 4, 16);  // rgba32f (the one-pole state must not be half float); 4 = the 16 px cell: exact at 1080p, an upper bound at 4K/8K (8160 blocks = 130 KB)
    AddInput(p12, kP4SourceStats, 0);   // FrameLevel fallback reads P4's APL
    p12.history = 1;      // the previous frame's slot is the temporal one-pole's state (WP2); no private copy
    p12.missingInputForm = true;   // without P11: frame level from P4's APL, else code only (LightLevelBlocks.h Mode)
    p12.refRenderMs = 0.02f;
    decls.push_back(p12);
}

// P13: the source ring. Views of the unpacked planes of the queued frames (owned by the queue / early upload): no copy,
// no bytes of its own. RenderOnly so the graph gives it no lane. Reference frames known ahead (the queue) are read
// through it; a LEAD on P13 is added with the K1 seal rule (a lead input is rejected by SlotTable until then).
inline void AppendSourceRingProduct(std::vector<ProductDecl>& decls)
{
    using detail::Make;
    using namespace VpIndicator;
    ProductDecl p13 = Make(kP13SourceRing, "p13_source_ring", "source ring (views)", Backend::RenderOnly, 0, Tier::T0,
                           Bit(kFull) | Bit(kContinuity), 0);
    p13.sourceFrame = true;
    p13.size.fixedBytes = 0;
    p13.laneVisible = true;   // the lane reads the queued planes through it: P10/P11/TD keep their lanes
    p13.ring = SourceRingContract();   // P13-DECL: keyed ring {key = source seq, window = BACK + 1 + lead (derived), pins <= 3}; 0 bytes either way
    decls.push_back(p13);
}

// TemporalDetail's products, redefined by doc 72 (unit v2). Every size here is the BUDGET-GOVERNED FLOOR ("stage 0": the
// repair of the still / dark regions plus the full-resolution mid band at the true source resolution, the least the budget grants); the
// governor adds stages while VRAM and ms headroom allow, each visible and each shed in the reverse order. The stages, their size
// rules and the full intended input lists (the framework limit is kMaxInputs = 16; the registry still declares only the first
// four inputs of each, reset-2 open item) are the contract table of
// modules/repair/temporal_detail/products/TdProductContracts.h. No fixed per-GPU tiers.
inline void AppendTemporalDetailProducts(std::vector<ProductDecl>& decls)
{
    using detail::AddInput;
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    const CounterMask content = Bit(kFull) | Bit(kContinuity);

    // td.blocks (id 16): per 16 px block ~28 B (state, origin slot, trail, per-band confidence, lighting layer, motion class...)
    // + the 8 px quadtree pool (<= 25%): {shift 4: 28 B}, {shift 3: 6 B}. SEQUENTIAL: it reads itself at lag 1 (ordered-chain lane
    // job, W1-SKG). The framework holds 16 inputs; the registry declares the first 4 today, the intended ~14 are in the contract table.
    ProductDecl an = Make(kTdBlocks, "td.blocks", "temporal detail blocks", Backend::GpuCompute, 1, Tier::T1,
                          content | Bit(kRebaseH) | Bit(kRebaseV), Bit(kSettingsRebase) | Bit(kSettingsAnalysis));
    AddInput(an, kP10GrainSplit, 0);
    AddInput(an, kP11RegionBlockStats, 0);
    AddInput(an, kP13SourceRing, 0);
    AddInput(an, kTdBlocks, 1);
    an.spanMask = content;          // a trail never crosses a slip / full change
    an.missingInputForm = true;     // after a resync the first frame has no lag-1 state: made from scratch (carry-forward / unknown)
    an.orderedChain = true;         // it reads itself at lag 1: the lane makes frame 0 in the reduced form and every later frame from a sealed predecessor
    AddTerm(an, 4, 28);
    // The 8 px quadtree pool holds at most 25% of the 8 px cells (about 6 B per 16 px block), but a size rule has no fraction term, so it is
    // declared at 100% of the cells (6 B x 4 cells per block): an over-declaration of ~18 B per 16 px block (0.6 MB at 4K) on purpose,
    // so the declared budget is never below the worst case. Documented in docs/design/product-graph.md.
    AddTerm(an, 3, 6);
    an.rebasedPlane = true;
    an.refRenderMs = 1.5f;
    decls.push_back(an);

    // td.memory (id 17): the WHOLE store (slots LT-A, LT-P, ST, NA, FP; bands B0 at 1/4 per axis, B1 at FULL resolution; chroma at
    // B0), module-owned through GpuAllocator / VramGovernor. Floor stage 0: {shift 2: 55 B}, {shift 1: 1 B}, {shift 0: 2 B}
    // (the full-resolution mid band); the governor adds the larger stages (contract table). Whole-store rule, so history 0.
    ProductDecl rs = Make(kTdMemory, "td.memory", "temporal detail memory (budget-governed store)", Backend::GpuCompute, 0,
                          Tier::T1, content | Bit(kRebaseH) | Bit(kRebaseV), Bit(kSettingsRebase) | Bit(kSettingsAnalysis));
    AddInput(rs, kTdBlocks, 0);
    AddInput(rs, kP10GrainSplit, 0);
    AddInput(rs, kP3AnalysisField, 0);
    AddInput(rs, kP13SourceRing, 0);
    AddTerm(rs, 2, 55);
    AddTerm(rs, 1, 1);
    AddTerm(rs, 0, 2);
    rs.singletonStore = true;   // one persistent store, rewritten in place, read at lag 1 by td.delta / td.anchor_pass; never governed as history
    rs.rebasedPlane = true;
    rs.planningSize = true;
    rs.refRenderMs = 1.0f;
    decls.push_back(rs);

    // td.anchor_pass (id 18): the anchor-repair pass, a T2 gap job chunked <= 1 ms; Transient (the shared arena, peak ~6 B1 planes
    // = 3 B/px; a shared maximum, not a sum). Shed first, visible ("anchor repair: light only").
    ProductDecl ad = Make(kTdAnchorPass, "td.anchor_pass", "temporal detail anchor pass", Backend::GpuCompute, 0, Tier::T2,
                          content | Bit(kRebaseH) | Bit(kRebaseV), Bit(kSettingsRebase) | Bit(kSettingsAnalysis));
    AddInput(ad, kP13SourceRing, 0);
    AddInput(ad, kP10GrainSplit, 0);
    AddInput(ad, kP11RegionBlockStats, 0);
    AddInput(ad, kTdMemory, 1);
    AddTerm(ad, 0, 3);
    ad.residency = Residency::Transient;
    ad.rebasedPlane = true;
    ad.refRenderMs = 3.0f;
    decls.push_back(ad);
}


// P14: the source identity record (doc 61 section 2.1, D-SID1). A HELD-STATE product: the source-resolution worker publishes
// it on each evaluation of the consensus and consumers read the latest sealed record (seq <= N), i.e. a lag >= 1 read, so it
// has no live-fill owner (the consensus is hysteretic: recomputing it on the render thread would differ). A record older than
// its maximum age is stale and every consumer falls back to the classical value, visibly. ~256 B of system RAM.
constexpr uint32_t kSourceIdentityRecordBytes = 256;
inline void AppendSourceIdentityProduct(std::vector<ProductDecl>& decls)
{
    using detail::AddInput;
    using detail::Make;
    using namespace VpIndicator;
    ProductDecl p = Make(kSourceIdentity, "p14_source_identity", "source identity (held state)", Backend::Cpu, 1,
                         Tier::T0, Bit(kFull) | Bit(kContinuity), Bit(kSettingsAnalysis));
    AddInput(p, kP5MonitorTiles, 0);   // through the monitor snapshot (the tiles' analysis)
    p.heldState = true;   // every catalog reader is a lag-1 held read (ProductCatalogTests pins it): no live pool
    p.size.fixedBytes = kSourceIdentityRecordBytes;
    p.residency = Residency::SystemRam;
    p.rarelyTouched = true;
    p.refRenderMs = 0.0f;
    decls.push_back(p);
}

// P14g: the source geometry record (doc 78 section 6, SID lead request; id 29, appended after the doc 72 list). Per axis the MEASURED and
// the APPLIED geometry (state, n, N, ratio, phase, kernel, sharpening, double scale, confidence), the active area, the coded-raster class,
// the reserved chroma chain, geometryGen / appliedGen. Like P14 it is HELD STATE: the source-resolution side (single writer) publishes it on
// each evaluation, consumers read the latest sealed record (seq <= N: a lag >= 1 read), there is no live fill, and a record older than
// its maximum age (SourceGeometry::MaxAgeUs: twice the longest evaluation interval) is stale and every consumer falls back to its
// delivered-raster / classical form, visibly. Cpu, T0, history 1, fixed little-endian layout of at most kSourceGeometryRecordBytes (the
// layout itself is the SourceGeometry unit, input/source_analysis/identity/SourceGeometryProduct.h; the SID build fills it). Provisional
// consumers: quality_pattern, coding_evidence, temporal detail, the adaptive scaler, the chroma stage and status (catalog rows).
constexpr uint32_t kSourceGeometryRecordBytes = 512;
inline void AppendSourceGeometryProduct(std::vector<ProductDecl>& decls)
{
    using detail::AddInput;
    using detail::Make;
    using namespace VpIndicator;
    ProductDecl p = Make(kSourceGeometry, "source_geometry", "source geometry (held state)", Backend::Cpu, 1, Tier::T0,
                         Bit(kFull) | Bit(kContinuity), Bit(kSettingsAnalysis));
    AddInput(p, kP5MonitorTiles, 0);   // like P14: the same monitor evaluation (single writer, the source-resolution side)
    p.heldState = true;
    p.size.fixedBytes = kSourceGeometryRecordBytes;
    p.residency = Residency::SystemRam;
    p.rarelyTouched = true;
    p.refRenderMs = 0.0f;
    decls.push_back(p);
}

// edge_map (fixed id 31; lead 8, owner reinstated 11-14, rule 3): the 3x3 Sobel gradient magnitude of the source luma, one R32F
// sample per source pixel in 10-bit codes (the one tap form, RegionEvidence::kSourceTapCodesPerUnit; R32F rather than r16f so a 12-bit source stays exact). A per-frame GPU memo filled by
// the owner fill (regions/EdgeMapFill.h) from the P13 ring views; the producer is the owner fill, there is no lane job. Readers acquire it
// (get-or-compute-and-publish): the focus map and the L-B5 busy-edge share; others may follow.
// Appends absent slots (default ProductDecl, id kNoProduct) until the next declaration lands at `upTo`; every padded id must be reserved.
inline void PadReservedUntil(std::vector<ProductDecl>& decls, ProductId upTo)
{
    while (decls.size() < size_t(upTo)) {
        assert(IsReservedProduct(ProductId(decls.size())));
        decls.push_back(ProductDecl());
    }
}

// p7f_camera_fit_field (CP-A1-D4-CAMLABEL-FIELDCOPY): the P7 fit's own field, a declared CPU lane product published by the camera worker in
// the same publish as P7(N) with P7's stamp (hdr.honoured copied from P7's claim). The slot's CPU buffer IS the storage of the field the labels
// read (grid, block size, forward vector and trust planes; link/CameraFitFieldPod.h): written once by the camera worker BEFORE it publishes P7,
// read only by P8 through the product, with no pool copy. Its one reader is P8. No declared input: it is written before P7's publish and P8
// compares its stamp with P7's, so a field without a sealed P7 is never used. Size: 12 B per 8x8 cell (the three float planes) plus a
// margin for a grid one block row / column larger than ceil(dims / 8); a field that does not fit is not published (P8 then has no labels).
inline void AppendCameraFitFieldProduct(std::vector<ProductDecl>& decls)
{
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    const CounterMask content = Bit(kFull) | Bit(kContinuity);
    ProductDecl p = Make(kCameraFitField, "p7f_camera_fit_field", "camera fit field", Backend::Cpu, 1, Tier::T0, content, Bit(kSettingsMotion));
    p.residency = Residency::SystemRam;
    p.spanMask = content;
    p.size.fixedBytes = 16384;   // pod header + the grid-rounding margin (see above)
    // The ahead fit's field is the engine's NATIVE cell grid, not the 16 px grid: a cell is 4 x 4 engine px of the engine's luma, which is
    // at most HALF the source size (VectorEngine: half-size luma, quarter on lowRes 4K), so a cell is >= 8 source px per axis and the cell
    // count is ceil(w/8) x ceil(h/8) (exactly CellsAt(d, 3)). Three float planes per cell. The 16 px seed/bridge field is 4 x smaller and fits.
    // CameraLane::Build checks this against the worst-case pod (CameraFitFieldPod.h WorstCaseFitFieldPodBytes) and fails visibly.
    AddTerm(p, 3, 12);
    p.refRenderMs = 0.01f;
    decls.push_back(p);
}

// band_memo (fixed id 30; C8 slice 8, coreplan-C8-8-U2): the per-frame LOW BAND of the grain unit (repair/grain_split, BandFromBase law): one separable
// Gaussian per (frame, BandKey), published by the owner fill (repair/grain_split/BandMemoFill.h) and discarded after the frame. It is the one blur the
// interpolator, the debander, DetailPulse, TextureRestore and the frame-quality monitor each computed privately (shared unit U2). Declared with the
// Cpu and GPU forms of the one key (the GPU form is the primary: GpuCompute); 4 B per cell per plane; reads P1 (the half plane) by nested Acquire.
// Appended BEFORE edge_map (id 31): the ids stay dense.
inline void AppendBandMemoProduct(std::vector<ProductDecl>& decls)
{
    using detail::AddInput;
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    ProductDecl p = Make(kBandMemo, "band_memo", "grain band memo (per frame)", Backend::GpuCompute, 1, Tier::T1,
                         Bit(kFull) | Bit(kContinuity), Bit(kSettingsAnalysis));
    p.sourceFrame = true;
    AddInput(p, kP1HalfLuma, 0);
    AddInput(p, kRebasedPlanes, 0);   // CF-D D2: a stage > 0 key reads the re-based planes (owner fill, RebasedPlanes.h)
    AddTerm(p, 1, 4);   // per plane-component, half resolution, float32 (a full-resolution key reserves its own cells at Acquire)
    p.refRenderMs = 0.3f;
    PadReservedUntil(decls, kBandMemo);
    decls.push_back(p);
}

// room_light (CF-1 CAM-2, fixed id 33): the smoothed room light of the one light-sensor filter (the LED intent's ambient filter publishes it;
// appearance/RoomLight.h reads it). HELD STATE like P14: a single writer, readers take the latest sealed record (lag >= 1), no live fill,
// no lane job. The record is a few floats (smoothed lux, phase, held/decayed, at-cut); with no sensor and no manual room it is simply absent
// and the appearance stage uses its manual room preset, visibly (catalog row, status line). Cpu, T0, history 1.
constexpr uint32_t kRoomLightRecordBytes = 64;
inline void AppendRoomLightProduct(std::vector<ProductDecl>& decls)
{
    using detail::Make;
    using namespace VpIndicator;
    ProductDecl p = Make(kRoomLight, "room_light", "room light (held state)", Backend::Cpu, 1, Tier::T0,
                         Bit(kFull) | Bit(kContinuity), Bit(kSettingsAnalysis));
    p.heldState = true;
    p.size.fixedBytes = kRoomLightRecordBytes;
    p.residency = Residency::SystemRam;
    p.rarelyTouched = true;
    p.refRenderMs = 0.0f;
    PadReservedUntil(decls, kRoomLight);
    decls.push_back(p);
}

// P17 focus_map (id 32, L-FOCUS, S18 F1): per P11 block defocus/change from kEdgeMap (lag 1/2), P11, P2, P7.
constexpr uint32_t kFocusMapBytesPerBlock = 8;
inline void AppendFocusMapProduct(std::vector<ProductDecl>& decls) {
    using detail::AddInput;
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    ProductDecl p = Make(kFocusMap, "focus_map", "focus map (defocus / focus change)", Backend::GpuCompute, 1, Tier::T1,
                         Bit(kFull) | Bit(kContinuity), Bit(kSettingsAnalysis) | Bit(kSettingsMotion));
    p.sourceFrame = true;
    p.missingInputForm = true;
    p.refRenderMs = 0.05f;
    AddInput(p, kEdgeMap, 1);
    AddInput(p, kEdgeMap, 2);
    AddInput(p, kP11RegionBlockStats, 1);
    AddInput(p, kP11RegionBlockStats, 2);
    AddInput(p, kP2VectorPair, 1);
    AddInput(p, kP7CameraFit, 1);
    AddTerm(p, 4, kFocusMapBytesPerBlock);
    PadReservedUntil(decls, kFocusMap);
    decls.push_back(p);
}

// Appends edge_map (31), focus_map (32), room_light (33), and pads 34; AppendGrainLevelProduct closes at 38 (face.mask 37, rebased_planes 38).
inline void AppendEdgeMapProduct(std::vector<ProductDecl>& decls) {
    using detail::AddInput;
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    ProductDecl p = Make(kEdgeMap, "edge_map", "edge map (source luma Sobel)", Backend::GpuCompute, 1, Tier::T0,
                         Bit(kFull) | Bit(kContinuity), Bit(kSettingsAnalysis));
    p.sourceFrame = true;
    p.refRenderMs = 0.05f;
    AddInput(p, kP13SourceRing, 0);
    AddTerm(p, 0, 8);
    PadReservedUntil(decls, kEdgeMap);
    decls.push_back(p);
    AppendFocusMapProduct(decls);
    AppendRoomLightProduct(decls);
    // ComposedVectors (id 34): unreserved shared per-block composed vector chains (depth 8+4, low-latency 10+0, bicubic warp).
    {
        ProductDecl cv = Make(kComposedVectors, "composed_vectors", "composed vectors (chain)", Backend::Cpu, 1, Tier::T1,
                              Bit(kFull) | Bit(kContinuity), Bit(kSettingsMotion));
        cv.residency = Residency::SystemRam;
        cv.missingInputForm = true;
        cv.refRenderMs = 0.4f;
        AddInput(cv, kP2VectorPair, 0);
        AddTerm(cv, 3, 16);
        PadReservedUntil(decls, kComposedVectors);
        decls.push_back(cv);
    }
    PadReservedUntil(decls, kP10gGrainLevel);
}

// face.mask (fixed id 37; brief C): per source frame, lag 0, computed once on the decoded source (SourceFrameTap luma; before
// repairs) by the unit's YuNet detector (ONNX Runtime DirectML), published as a CPU record: 16 B header + 32 boxes * 20 B (656 B
// fixed, matching FaceMask::kFixedBytes), u8 confidence per 16-px cell (shift 4), u8 soft feathering mask per 4-px texel (shift 2).
// Owner fill (no lane job; class Derived, reader-driven like P10g); face_detect = off (default) registers nothing (no cost).
constexpr uint32_t kFaceMaskFixedBytes = 16u + 32u * 20u;
inline void AppendFaceMaskProduct(std::vector<ProductDecl>& decls)
{
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    ProductDecl p = Make(kFaceMask, "face.mask", "face mask", Backend::Cpu, 0, Tier::T1, Bit(kFull) | Bit(kContinuity), Bit(kSettingsAnalysis));
    p.sourceFrame = true;
    p.residency = Residency::SystemRam;
    p.size.fixedBytes = kFaceMaskFixedBytes;
    AddTerm(p, 4, 1);   // confidence per 16-px cell (FaceMask::kCellShift = 4)
    AddTerm(p, 2, 1);   // soft mask per 4-px texel (FaceMask::kSoftShift = 2)
    p.refRenderMs = 0.0f;
    PadReservedUntil(decls, kFaceMask);
    decls.push_back(p);
}

// rebased_planes (fixed id 38; CF-D D1): the planes of the frame after scaling.rebase, as GPU VIEWS of the textures the re-base stage already made
// (0 bytes, 0 extra compute, no lane: RenderOnly like P13). Keyed per plane: VariantKey{stage = StageAfter(scaling.rebase), plane (the P13 plane
// convention: 1 = first plane, 2, 3), width x height of that plane (0 = any size)}. Owner: scaling/rebase (RebaseOwnerFills). The re-base stage
// publishes them per render frame; a frame the stage did not re-base is absent, and the owner fill declines with that cause (never a silent read).
inline void AppendRebasedPlanesProduct(std::vector<ProductDecl>& decls)
{
    using detail::Make;
    using namespace VpIndicator;
    ProductDecl p = Make(kRebasedPlanes, "rebased_planes", "re-based source planes (views)", Backend::RenderOnly, 0, Tier::T0,
                         Bit(kFull) | Bit(kContinuity) | Bit(kRebaseH) | Bit(kRebaseV), Bit(kSettingsRebase));
    p.sourceFrame = true;
    p.size.fixedBytes = 0;
    p.laneVisible = true;   // 0-byte externally-owned view (like P13): never demotes P10/P11 lane readers or inflates live-pool spares
    PadReservedUntil(decls, kRebasedPlanes);
    decls.push_back(p);
}

// grain.split.d (P10d, fixed id 39; F34 M3): the single-frame grain-split detail band D = Y/cu - base*baseScale (R32F, 4 B/px),
// extracted ONCE per frame from its existing single-frame P10 split and kept across the declared grain window (8..10 back),
// then released behind the window. Full P10 splits stay frame-scoped so neighbours never re-split every frame.
inline void AppendGrainSplitDProduct(std::vector<ProductDecl>& decls)
{
    using detail::AddInput;
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    ProductDecl p = Make(kP10dSingleSplitD, "grain.split.d", "single-frame grain-split D band", Backend::GpuCompute, 0,
                         Tier::T1, Bit(kFull), Bit(kSettingsAnalysis));
    p.sourceFrame = true;
    AddInput(p, kP10GrainSplit, 0);
    AddInput(p, kP13SourceRing, 0);
    AddTerm(p, 0, 4);   // one R32F texel per full-res luma pixel (4 B/px; ~33 MB at 4K vs 133 MB full P10 split)
    p.refRenderMs = 0.08f;
    PadReservedUntil(decls, kP10dSingleSplitD);
    decls.push_back(p);
}

// scene_camera (fixed id 40; CAMERA-BUILD-SPEC-2 s6): per-pair 1080p-reference scene camera record produced inside
// MotionWarp::Estimate and served read-only by SceneCameraFill.h (asking never calculates).
// Key: (fromFrame, toFrame, streamEra). Packed POD size = 132 bytes (3x8 + 4 + 9x4 + 9x4 + 5x4 + 3x4).
constexpr uint32_t kSceneCameraRecordBytes = 132u;
inline void AppendSceneCameraProduct(std::vector<ProductDecl>& decls)
{
    using detail::Make;
    using namespace VpIndicator;
    const CounterMask content = Bit(kFull) | Bit(kContinuity);
    ProductDecl p = Make(kSceneCamera, "scene_camera", "scene camera", Backend::Cpu, 1,
                         Tier::T1, content, Bit(kSettingsMotion));
    p.residency = Residency::SystemRam;
    p.size.fixedBytes = kSceneCameraRecordBytes;
    p.spanMask = content;
    p.missingInputForm = true;
    p.refRenderMs = 0.0f;
    PadReservedUntil(decls, kSceneCamera);
    decls.push_back(p);
}

// grain.level (P10g, fixed id 35; refs/120 T3, coreplan-C10-15b-PC-grain.md:19): the per-block grain level of the source luma, one
// RGBA32F texel per 16-px block (shift 4) = {N_b noise variance in codes^2, temporal gate g, retained share f'^2 * N_b, lag-1 correlation}.
// A per-frame GPU memo filled by the owner fill (grain_split/GrainLevelGpu.h) from the P10 grain split it acquires (variant form); the
// producer is the owner fill, there is no lane job (class Derived, like P12). Until the temporal passes are costed (GrainLevel.h: no GPU
// kernel without a measured 4K cost) the fill publishes the SINGLE-FRAME law, which equals the unit-4 law exactly (g = 0, lag-1 = -1
// "not measured"), and says so visibly (Fallbacks "grain_level_temporal"; declines and missing registrations have their own Fallbacks
// lines, GrainLevelGpu.h). T5 gates (GrainLevelGpu.h header): not compiled yet, GPU parity, 4K cost, this refRenderMs. RGBA32F rather than refs/120's rgba16f: N_b in
// codes^2 of a 12-bit source exceeds what fp16 holds exactly (precision rule 7).
inline void AppendGrainLevelProduct(std::vector<ProductDecl>& decls)
{
    using detail::AddInput;
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    ProductDecl p = Make(kP10gGrainLevel, "grain.level", "grain level (P10g)", Backend::GpuCompute, 1, Tier::T1,
                         Bit(kFull) | Bit(kContinuity), Bit(kSettingsAnalysis));
    p.sourceFrame = true;
    AddInput(p, kP10GrainSplit, 0);
    AddInput(p, kP13SourceRing, 0);   // the frame's luma facts (size, bit encoding) that key the P10 variant it acquires
    AddTerm(p, 4, 16);   // one RGBA32F texel per 16-px block
    p.refRenderMs = 0.05f; // PLACEHOLDER (T5 gate 4): replaced by the T5 measured cost of the single-frame pass (T5 gate 3)
    PadReservedUntil(decls, kP10gGrainLevel);
    decls.push_back(p);
    PadReservedUntil(decls, kCameraFitField);
    AppendCameraFitFieldProduct(decls);
    AppendFaceMaskProduct(decls);
    AppendRebasedPlanesProduct(decls);
    AppendGrainSplitDProduct(decls);
    AppendSceneCameraProduct(decls);
    PadReservedUntil(decls, kSkeletonProductEnd);
}

// p7g_camera_guide (doc 56, K4-1; claimed as id 20 by CameraGuideProduct.h, registered here): the measurement plan for pair N is a
// pure function of camera(N) = P7(N) and P4(N), known ahead and declared as a lane product. d = 0 (refs 93-prep-cam-d0): the fit of
// the SAME pair, published on time from the ahead field before the matcher of N runs; a pair whose camera is not ready in time runs
// unguided (counted, visible). There is no late path and no measured lag.
constexpr uint8_t kGuideDefaultLag = 0;
constexpr uint32_t kGuideBytesPerBlock = 20;   // RGBA32F guide + R32F code per 16 px block
inline void AppendCameraGuideProduct(std::vector<ProductDecl>& decls)
{
    using detail::AddInput;
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    const CounterMask content = Bit(kFull) | Bit(kContinuity);
    ProductDecl p = Make(kP7gCameraGuide, "p7g_camera_guide", "camera guide", Backend::Cpu, 0, Tier::T0, content, Bit(kSettingsMotion));
    AddInput(p, kP7CameraFit, kGuideDefaultLag);
    AddInput(p, kP4SourceStats, 0);
    p.residency = Residency::SystemRam;
    p.spanMask = content;   // a pair spanning a slip / full change has no guidance
    AddTerm(p, 4, kGuideBytesPerBlock);
    p.size.fixedBytes = 256;
    p.refRenderMs = 0.05f;
    decls.push_back(p);
}

// The temporal-detail engine's products and the precursors it needs (doc 72, section 1; the engine itself is built in reset 2).
// Reset 1 declares the ids, contracts, sizes and fill rules and wires the consumers' read paths against them; the placeholder
// producers publish "absent" and every reader runs its classical form (visibly, once the engine is requested). Sizes are the
// BUDGET-GOVERNED FLOOR (stage 0); the larger stages of each budget-governed buffer are in
// modules/repair/temporal_detail/products/TdProductContracts.h. The framework limit is now kMaxInputs = 16 / kMaxConsumes = 10,
// but the registry still declares only the first 4 inputs of each intended list (kDeclaredInputsToday in the tests; a reset-2
// open item: short-queue substitutes for the lead edges). Nothing is silently dropped: the contract table records the full
// intended list, which a test compares.
// Record histories are SECONDS of source time; the frame count follows the measured source rate (the same rule as the guide lag).
// The depth is DERIVED FROM THE CONFIGURED QUEUE (owner ruling 2026-11-07), not a fixed number of seconds:
//   history_seconds = max(floor_seconds, queue_multiple x queue_frames x measured source period)
// where queue_frames = render-ahead R + lane lead L + look-ahead walk frames (QueueFramesFor), the floor is the record's own minimum
// (2.0 s quality_pattern, 0.25 s td.trail_summary) and queue_multiple is the record's declared share of the queue (1 for both today;
// a later best-frame detector can declare more, for example 4 s on a long queue). frames = HistoryFramesFor(history_seconds, period).
// The range is therefore floor .. kRecordHistoryMax frames, with the cap note below when the queue (not the rate) asks for more.
// `sourcePeriodMs <= 0` (unmeasured: the status/planning view, tests) declares the field's maximum, kRecordHistoryMax: the records
// are tens of bytes, so the bound costs kilobytes and never under-declares. `minFrames` keeps the structural floor of the record
// (the lags its readers use). A rebuild with the measured period replaces the figure (SkeletonProducts(..., sourcePeriodMs)).
// Node::ring and Node::livePool are uint8_t: a graph that needs more slots is REJECTED by BuildGraph (visible reason), never clamped.
// The record histories therefore stop short of 255 by kRingHeadroomFrames, the room the product's other slot terms need
// (render-ahead R + lane lead L + the lane-owned buffer + the held-span slot + the look-ahead lead slots; for the live pool R + the
// held-span slot + the spare per lane-read input reference x jobs in flight). 32 covers R, L and the spares of every catalog product
// with a wide margin (tests pin ring >= history + 1 at unmeasured and 240 fps); a setting that needs more is rejected by BuildGraph.
constexpr unsigned kSlotCountMax = 255;
constexpr unsigned kRingHeadroomFrames = 32;
constexpr uint8_t kRecordHistoryMax = static_cast<uint8_t>(kSlotCountMax - kRingHeadroomFrames);
// Frames the configured queue holds: render-ahead R + lane lead L + the look-ahead walk (the GraphSettings terms the skeleton knows).
inline unsigned QueueFramesFor(unsigned renderAhead, unsigned laneLead, unsigned lookAheadFrames)
{
    return unsigned(VpSkeleton::QueueFrames(renderAhead, laneLead, lookAheadFrames));   // THE one R + L + W (QueueFrames.h)
}
// max(floor, queue_multiple x queue_frames x period). Unmeasured (period <= 0): the floor (HistoryFramesFor then declares the cap).
inline double RecordHistorySeconds(double floorSeconds, double queueMultiple, unsigned queueFrames, double sourcePeriodMs)
{
    if (!(sourcePeriodMs > 0.0))
        return floorSeconds;
    const double queueSeconds = queueMultiple * double(queueFrames) * sourcePeriodMs / 1000.0;
    return queueSeconds > floorSeconds ? queueSeconds : floorSeconds;
}
inline uint8_t HistoryFramesFor(double seconds, double sourcePeriodMs, uint8_t minFrames)
{
    if (!(sourcePeriodMs > 0.0) || !(seconds > 0.0))
        return kRecordHistoryMax;
    const double frames = std::ceil(seconds * 1000.0 / sourcePeriodMs - 1e-9);
    const double clamped = (std::min)(double(kRecordHistoryMax), (std::max)(double(minFrames), frames));
    return static_cast<uint8_t>(clamped);
}
// True when the measured period asks for more frames than kRecordHistoryMax (the cap engaged); false when unmeasured.
inline bool RecordHistoryCapped(double seconds, double sourcePeriodMs)
{
    if (!(sourcePeriodMs > 0.0) || !(seconds > 0.0))
        return false;
    return std::ceil(seconds * 1000.0 / sourcePeriodMs - 1e-9) > double(kRecordHistoryMax);
}
constexpr double kQualityPatternHistorySeconds = 2.0;   // P15 looks back over this much source time (GOP / mini-GOP structure)
constexpr uint8_t kQualityPatternMinFrames = 8;         // structural: the lags the pattern readers use (lead 2 + lag 1 + the frame)
constexpr double kTdTrailSummaryHistorySeconds = 0.25;  // source identity folds the last quarter second of trail summaries
constexpr uint8_t kTdTrailSummaryMinFrames = 3;         // structural: the frame, lag 1 (source identity) and one in flight
// The declared queue multiple of each record: how many queues' worth of source time it keeps (1 = exactly the queue).
constexpr double kQualityPatternQueueMultiple = 1.0;
constexpr double kTdTrailSummaryQueueMultiple = 1.0;
inline uint8_t QualityPatternHistoryFrames(double sourcePeriodMs, unsigned queueFrames = 0)
{
    return HistoryFramesFor(RecordHistorySeconds(kQualityPatternHistorySeconds, kQualityPatternQueueMultiple, queueFrames, sourcePeriodMs),
                            sourcePeriodMs, kQualityPatternMinFrames);
}
inline uint8_t TdTrailSummaryHistoryFrames(double sourcePeriodMs, unsigned queueFrames = 0)
{
    return HistoryFramesFor(RecordHistorySeconds(kTdTrailSummaryHistorySeconds, kTdTrailSummaryQueueMultiple, queueFrames, sourcePeriodMs),
                            sourcePeriodMs, kTdTrailSummaryMinFrames);
}
// "" when no record history is capped at this measured period, else the plain note for status / Fallbacks (the cap is never silent):
// "quality pattern history capped at 223 frames (source rate above 111.5 fps)". The rate where the cap starts is frames / floor seconds.
// When the QUEUE sets the depth (queue seconds above the floor) the cap does not depend on the rate: "... capped at 223 frames (the
// configured queue asks for N frames)". `queueFrames` = QueueFramesFor(...) of the graph being described (0: no queue term).
// `qualityPattern` / `trailSummary`: only the records that are actually in the graph being described (ProductGraph.h GraphHistoryCapNote).
inline std::string RecordHistoryCapNote(double sourcePeriodMs, bool qualityPattern = true, bool trailSummary = true, unsigned queueFrames = 0)
{
    std::string note;
    const struct {
    	const char* name;
    	double floorSeconds;
    	double queueMultiple;
    	bool present;
    } records[] = {
        { "quality pattern", kQualityPatternHistorySeconds, kQualityPatternQueueMultiple, qualityPattern },
        { "td trail summary", kTdTrailSummaryHistorySeconds, kTdTrailSummaryQueueMultiple, trailSummary } };
    for (const auto& r : records) {
        const double seconds = RecordHistorySeconds(r.floorSeconds, r.queueMultiple, queueFrames, sourcePeriodMs);
        if (!r.present || !RecordHistoryCapped(seconds, sourcePeriodMs))
            continue;
        char text[200] = {};
        if (seconds > r.floorSeconds)   // the queue sets the depth: the cap is a frame count, whatever the rate
            std::snprintf(text, sizeof(text), "%s history capped at %u frames (the configured queue asks for %u frames)", r.name,
                          unsigned(kRecordHistoryMax), unsigned(std::ceil(r.queueMultiple * double(queueFrames) - 1e-9)));
        else
            std::snprintf(text, sizeof(text), "%s history capped at %u frames (source rate above %.1f fps)", r.name,
                          unsigned(kRecordHistoryMax), double(kRecordHistoryMax) / r.floorSeconds);
        note += (note.empty() ? "" : "; ") + std::string(text);
    }
    return note;
}
constexpr uint32_t kQualityPatternBytes = 64;
constexpr uint32_t kCodingEvidenceSummaryBytes = 256;
constexpr uint32_t kTdTrailSummaryBytes = 256;
inline void AppendTemporalDetailEngineProducts(std::vector<ProductDecl>& decls, double sourcePeriodMs = 0.0, unsigned queueFrames = 0)
{
    using detail::AddInput;
    using detail::AddLead;
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    const CounterMask content = Bit(kFull) | Bit(kContinuity);
    const CounterMask tdSettings = Bit(kSettingsRebase) | Bit(kSettingsAnalysis);
    const CounterMask rebased = content | Bit(kRebaseH) | Bit(kRebaseV);
    const uint8_t qualityPatternHistory = QualityPatternHistoryFrames(sourcePeriodMs, queueFrames);
    const uint8_t trailSummaryHistory = TdTrailSummaryHistoryFrames(sourcePeriodMs, queueFrames);

    // coding_evidence (P16): per 8x8 block 8 B (hash32, blockiness u16, copy u8, phase u8) + a 256 B per-frame summary; history 2.
    ProductDecl ce = Make(kCodingEvidence, "coding_evidence", "coding evidence (P16)", Backend::GpuCompute, 2, Tier::T0, rebased,
                          tdSettings);
    AddInput(ce, kP10GrainSplit, 0);
    AddInput(ce, kP11RegionBlockStats, 0);
    AddInput(ce, kP13SourceRing, 0);
    // No self read (15d J5): the CPU per-tile owner fill (regions/CodingEvidence.cpp MakeOwnerFill) measures the staged P5 tile pack and
    // reads no history, so P16 is not an ordered chain. The GPU fused P11 pass (hash32 / copy vs N-1) re-declares lag 1 (then lag 2) with
    // a real Acquire(kCodingEvidence, seq - 1) in its fill. History 2 (the contract's N-1 / N-2 depth) and missingInputForm stay.
    AddTerm(ce, 3, 8);
    ce.size.fixedBytes = kCodingEvidenceSummaryBytes;
    ce.rebasedPlane = true;
    ce.spanMask = content;          // copy flags vs N-1 / N-2 are invalid across a slip
    ce.missingInputForm = true;
    ce.refRenderMs = 0.2f;
    decls.push_back(ce);

    // quality_pattern (P15): a CPU POD (~64 B) per unique source frame, history = max(kQualityPatternHistorySeconds, queue x period) at the measured source rate, a per-frame LANE product (not P14's held state):
    // role at lead 2. Short-queue substitute: P15c (visible "frame pattern: provisional").
    ProductDecl qp = Make(kQualityPattern, "quality_pattern", "frame quality pattern (P15)", Backend::Cpu, qualityPatternHistory,
                          Tier::T0, content, Bit(kSettingsAnalysis));
    AddInput(qp, kCodingEvidence, 0);
    AddLead(qp, kCodingEvidence, 1);
    AddLead(qp, kCodingEvidence, 2);
    AddInput(qp, kQualityPattern, 1);
    // P15-DECL (coordinator ruling, doc 91 frame-role line): the detector's picture inputs are DECLARED here, next to coding_evidence.
    // FrameQuality (identity/FrameQuality.h: min(resolution term, relative noise term) over the monitor tiles) is read as a VIEW of the P5
    // monitor tiles (lag 0; flagged ViewIsActual in ProductCatalog.h), and P14 source identity (SourceQualityView.h, the ONE read API
    // of the held-state record) is a held read at lag 1 (a held-state product is never read at lag 0). No producer exists yet: both
    // reads are inert declarations and the graph states what the detector will read.
    AddInput(qp, kP5MonitorTiles, 0);
    AddInput(qp, kSourceIdentity, 1);
    // FP3: the cut / fade / flash of each frame the detector is fed comes from the shared U7 judge over the P4 record pair (f - 1, f)
    // (CutFadeJudge::ClassifyEvents, the same one every consumer uses; no private cut test). The job of frame N pushes frame N + 2, so the pair
    // is lag 1, lag 0, lead 1, lead 2 of P4. The summary of P16 itself is read through the CodingEvidence::SummaryRegistry (ProductFlags: ExternalView).
    AddInput(qp, kP4SourceStats, 0);
    AddInput(qp, kP4SourceStats, 1);
    AddLead(qp, kP4SourceStats, 1);
    AddLead(qp, kP4SourceStats, 2);
    qp.size.fixedBytes = kQualityPatternBytes;
    qp.residency = Residency::SystemRam;
    qp.variants = Variants::NonIdentical;
    qp.spanMask = content;
    qp.missingInputForm = true;     // no history yet: role "unknown"
    qp.orderedChain = true;         // self lag 1: ordered-chain lane jobs
    qp.shortQueueSubstitute = kQualityPatternCausal;
    decls.push_back(qp);

    // quality_pattern.causal (P15c): no lead, may not read P15.
    ProductDecl qc = Make(kQualityPatternCausal, "quality_pattern.causal", "frame quality pattern, causal (P15c)", Backend::Cpu,
                          qualityPatternHistory, Tier::T0, content, Bit(kSettingsAnalysis));
    AddInput(qc, kCodingEvidence, 0);
    AddInput(qc, kQualityPatternCausal, 1);
    AddInput(qc, kP5MonitorTiles, 0);    // P15-DECL: the same two picture inputs as P15 (see there); P15c reads no lead and not P15
    AddInput(qc, kSourceIdentity, 1);
    AddInput(qc, kP4SourceStats, 0);     // FP3: cut / fade of the frame from the U7 judge over the P4 pair (f - 1, f), as P15 (see there)
    AddInput(qc, kP4SourceStats, 1);
    qc.size.fixedBytes = kQualityPatternBytes;
    qc.residency = Residency::SystemRam;
    qc.spanMask = content;
    qc.missingInputForm = true;
    qc.orderedChain = true;         // self lag 1: ordered-chain lane jobs
    decls.push_back(qc);

    // refined_field (P3r): DMVR-style per 8x8 block 8 B (vector RG16F, confidence u8, flags u8); runs only when P3 exists. The
    // per-pixel BDOF/PROF offsets are NOT a product (dropped, doc 72): consumers derive them on the fly from U15's accessor.
    ProductDecl rf = Make(kRefinedField, "refined_field", "refined field (P3r)", Backend::GpuCompute, 1, Tier::T0, content,
                          Bit(kSettingsMotion));
    AddInput(rf, kP3AnalysisField, 0);
    AddInput(rf, kP1HalfLuma, 0);
    AddInput(rf, kP1HalfLuma, 1);
    AddInput(rf, kP8CameraLabels, 0);
    AddTerm(rf, 3, 8);
    rf.spanMask = content;
    rf.variants = Variants::NonIdentical;   // reduced = the unrefined P3 (visible "motion: refinement late")
    rf.refRenderMs = 0.3f;
    decls.push_back(rf);

    // td.anchor_refs: received full-resolution luma of the last anchors (R16 per slot, up to 3). Budget-governed: the floor is 0
    // (static / camera mode uses P16 hashes and the P13 lag-1 view); the governor adds slots.
    ProductDecl ar = Make(kTdAnchorRefs, "td.anchor_refs", "td anchor references", Backend::GpuCompute, 0, Tier::T1, rebased,
                          tdSettings);
    AddInput(ar, kP13SourceRing, 0);
    AddInput(ar, kQualityPattern, 0);
    ar.rebasedPlane = true;
    ar.planningSize = true;
    ar.refRenderMs = 0.05f;
    decls.push_back(ar);

    // td.delta: the lane -> render hand-off (Delta0 at 1/4 resolution: 3 x R16F; band weights RGBA8 per 16 px block). Floor
    // {shift 2: 6 B}, {shift 4: 4 B}; the full-resolution Delta1 atlas is a governed stage. Ring = lane lead + 1.
    ProductDecl dl = Make(kTdDelta, "td.delta", "td repair delta", Backend::GpuCompute, 0, Tier::T1, rebased, tdSettings);
    AddInput(dl, kTdBlocks, 0);
    AddInput(dl, kTdMemory, 1);
    AddInput(dl, kP13SourceRing, 0);
    AddTerm(dl, 2, 6);
    AddTerm(dl, 4, 4);
    dl.rebasedPlane = true;
    dl.planningSize = true;
    dl.variants = Variants::NonIdentical;   // reduced = carry-forward (visible "temporal detail: lane late (carried)")
    dl.refRenderMs = 0.4f;
    decls.push_back(dl);

    // td.maps: THE consumer-facing product: per 16 px block 3 x RGBA16F = 12 named fields (24 B), read only through U19 TdMapsView.
    ProductDecl tm = Make(kTdMaps, "td.maps", "td consumer maps (U19 TdMapsView)", Backend::GpuCompute, 0, Tier::T1,
                          rebased | Bit(kSettingsOutput), tdSettings | Bit(kSettingsOutput));
    AddInput(tm, kTdBlocks, 0);
    AddInput(tm, kP10GrainSplit, 0);
    AddInput(tm, kCodingEvidence, 0);
    AddInput(tm, kRefinedField, 0);
    AddTerm(tm, 4, 24);
    tm.rebasedPlane = true;
    tm.variants = Variants::NonIdentical;
    tm.refRenderMs = 0.1f;
    decls.push_back(tm);

    // td.trail_summary: a CPU record per frame (256 B, history = max(kTdTrailSummaryHistorySeconds, queue x period) at the measured source rate) for source identity (lag >= 1), status and logs.
    ProductDecl ts = Make(kTdTrailSummary, "td.trail_summary", "td trail summary", Backend::Cpu, trailSummaryHistory, Tier::T1, content,
                          Bit(kSettingsAnalysis));
    AddInput(ts, kTdBlocks, 0);
    ts.size.fixedBytes = kTdTrailSummaryBytes;
    ts.residency = Residency::SystemRam;
    ts.rarelyTouched = true;
    ts.missingInputForm = true;
    decls.push_back(ts);
}

// The registry the skeleton runs with: the first products, the camera products, then P10..P13, the TemporalDetail
// products, P14, p7g, the temporal-detail engine products and P14g source_geometry, in fixed id order. THE one assembly point.
// `compactGrain` / `compactChroma`: the GRANTED storage of P10 (luma) and P10c (chroma planes).
// `sourcePeriodMs`: the measured source frame period (0 = unmeasured), which sets the frame counts of the record histories.
// `queueFrames`: QueueFramesFor(render-ahead, lane lead, look-ahead) of the configured queue; with the period it lifts a record history
// above its floor (RecordHistorySeconds). 0 = no queue term (the floor).
inline Registry SkeletonProducts(bool compactGrain, bool compactChroma, double sourcePeriodMs = 0.0, unsigned queueFrames = 0)
{
    std::vector<ProductDecl> d = FirstProducts().All();
    AppendCameraProducts(d);
    AppendGrainSplitProducts(d, compactGrain, compactChroma);
    AppendRegionProducts(d);
    AppendSourceRingProduct(d);
    AppendTemporalDetailProducts(d);
    AppendSourceIdentityProduct(d);
    AppendCameraGuideProduct(d);
    AppendTemporalDetailEngineProducts(d, sourcePeriodMs, queueFrames);
    AppendSourceGeometryProduct(d);   // wave S2: P14g, appended after the doc 72 list
    AppendBandMemoProduct(d);         // C8 slice 8: fixed id 30, after source_geometry (U2 band memo)
    AppendEdgeMapProduct(d);          // L-B5 / rule 3: fixed id 31; pads reserved ids 32..34
    AppendGrainLevelProduct(d);       // P10g T3: fixed id 35 + camera fit field id 36 (Size() == kSkeletonProductEnd)
    return Registry(std::move(d));
}
inline Registry SkeletonProducts(bool compactGrain = false) { return SkeletonProducts(compactGrain, compactGrain); }

// A component's consumption: which products it reads, and at which lag.
struct ConsumeRef {
    ProductId product = kNoProduct;
    uint8_t lag = 0;
};

constexpr size_t kMaxConsumes = 10;

struct ConsumerDecl {
    uint16_t id = 0;
    const char* name = "";
    uint8_t count = 0;
    std::array<ConsumeRef, kMaxConsumes> consumes{};
    bool holdsSpan = false;       // holds the next frame's product through the presentation span
    bool hasReducedMode = false;  // can run visibly reduced when a product is dropped (regulator)
    // Set by AddConsume when more than kMaxConsumes reads were named: the extra read was NOT recorded.
    // BuildGraph rejects the graph with a plain reason (fail closed, visible; Release has no assert).
    bool overflow = false;
    // GF-P1 (lead ruling; owner OD 2026-11-14: ahead cap 6, derived from active consumers): how many frames past the render seal
    // this ACTIVE consumer reads the products it consumes (0 = render frame and behind only). The binder gives each lane fill the
    // largest request of the consumers that read it (SkeletonAcquireLane.h LaneAheadDepthOf), capped at kAheadCeiling; a request
    // above the ceiling is shown by the window's ceiling notice. Not part of the graph (ConsumerFingerprint leaves it out).
    uint8_t aheadDepth = 0;
};

inline void AddConsume(ConsumerDecl& c, ProductId p, uint8_t lag = 0)
{
    assert(c.count < kMaxConsumes);   // a consumer never silently drops a read
    if (c.count < kMaxConsumes) {
        c.consumes[c.count].product = p;
        c.consumes[c.count].lag = lag;
        ++c.count;
    } else {
        c.overflow = true;
    }
}

} // namespace VpSkeleton
