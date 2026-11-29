// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// input.source_analysis/face: the out-of-line registry entries of face.mask (kFaceMask, fixed id 37; brief C). Products.h and
// ProductCatalog.h only DECLARE these and call them on their existing lines, so no face line compiles in a Bill translation unit
// that includes those shared headers (hook-lines tu rule; coordinator 11-29). Every binary that uses the registry links this file
// (VideoProcessor-Lib with ProductSlots.cpp / FallbackCatalog.cpp, and the Beta test projects).
#include <VP-V/core/ProductCatalog.h>
#include <VP-V/core/Products.h>
#include <VP-V/modules/input/source_analysis/face/FaceMask.h>

namespace VpSkeleton {

// face.mask: per source frame, lag 0, made ONCE on the decoded source (the SourceFrameTap luma the lane reads; before the repairs)
// by the unit's YuNet detector (ONNX Runtime DirectML), published as a CPU record: FaceMask::kFixedBytes (header + up to 32 boxes),
// one u8 confidence per 16-px cell (0 = no face .. 255 = face) and one u8 per 4-px texel of the soft feathering mask. The producer
// is the owner fill (no lane job; class Derived, reader-driven like P10g); face_detect = off (default) registers nothing: no product,
// no cost. refRenderMs 0: the inference runs on the unit's worker, not in the render (its measured cost is on the status line).
void AppendFaceMaskProduct(std::vector<ProductDecl>& decls)
{
    using detail::AddTerm;
    using detail::Make;
    using namespace VpIndicator;
    ProductDecl p = Make(kFaceMask, "face.mask", "face mask", Backend::Cpu, 0, Tier::T1, Bit(kFull) | Bit(kContinuity), Bit(kSettingsAnalysis));
    p.sourceFrame = true;
    p.residency = Residency::SystemRam;
    p.size.fixedBytes = uint32_t(FaceMask::kFixedBytes);
    AddTerm(p, uint8_t(FaceMask::kCellShift), 1);   // confidence per 16-px cell
    AddTerm(p, uint8_t(FaceMask::kSoftShift), 1);   // soft mask per 4-px texel
    p.refRenderMs = 0.0f;
    PadReservedUntil(decls, kFaceMask);
    decls.push_back(p);
}

namespace Catalog {

// The owner row: the unit's version is FaceMask::kUnitVersion (a law / layout change bumps it, and readers built against another
// number engage the visible unit-version fallback).
std::vector<ProductRow> WithFaceMaskRow(std::vector<ProductRow> rows)
{
    rows.push_back({ kFaceMask, "input/source_analysis/face", FaceMask::kUnitVersion, "" });
    return rows;
}

// The DECLARED readers (owner 2026-11-28 ~20:50), each wired later behind its own switch and listed in UnwiredConsumers until then.
// Lag 0 (the frame's own faces); absent = the reader runs without face protection and says so ("product.face_mask"). TD v2 luma /
// chroma: the faceMask cell input becomes a graded M / H weight (design note C8 / C10).
void AppendFaceMaskConsumerRows(std::vector<ConsumerRow>& r)
{
    const FallbackKind own = FallbackKind::OwnReduced;
    r.push_back(MakeRow(32, "temporal detail luma (face mask)", "VP-V/modules/repair/temporal_detail", PathwayUnit::Repair, 25,
                        { kFaceMask }, own, "product.face_mask"));
    r.back().family = "temporal detail";
    r.push_back(MakeRow(33, "temporal detail chroma (face mask)", "VP-V/modules/repair/temporal_detail", PathwayUnit::Repair, 26,
                        { kFaceMask }, own, "product.face_mask"));
    r.back().family = "temporal detail";
    r.push_back(MakeRow(34, "scaler (face mask: no stretch / NLS warping, sharpening limits)", "VP-V/modules/scaling/output",
                        PathwayUnit::Scaling, 22, { kFaceMask }, own, "product.face_mask"));
    r.push_back(MakeRow(35, "sharpening (face mask: the sharp upscaler residual)", "VP-V/modules/scaling/output", PathwayUnit::Scaling, 23,
                        { kFaceMask }, own, "product.face_mask"));
    r.push_back(MakeRow(36, "dither (face mask: no patterning on skin)", "VP-V/modules/output/dither", PathwayUnit::Output, 17,
                        { kFaceMask }, own, "product.face_mask"));
}

std::vector<UnwiredConsumer> WithFaceMaskUnwired(std::vector<UnwiredConsumer> rows)
{
    rows.push_back({ uint16_t(kCatalogConsumerIdBase + 32), "TD face (luma)", "no renderer call site (declared read path only; waits for the TD v2 rebase on W6)" });
    rows.push_back({ uint16_t(kCatalogConsumerIdBase + 33), "TD face (chroma)", "no renderer call site (declared read path only; waits for the TD v2 rebase on W6)" });
    rows.push_back({ uint16_t(kCatalogConsumerIdBase + 34), "scaler face", "no renderer call site (declared read path only)" });
    rows.push_back({ uint16_t(kCatalogConsumerIdBase + 35), "sharpening face", "no renderer call site (declared read path only)" });
    rows.push_back({ uint16_t(kCatalogConsumerIdBase + 36), "dither face", "no renderer call site (declared read path only)" });
    return rows;
}

} // namespace Catalog
} // namespace VpSkeleton
