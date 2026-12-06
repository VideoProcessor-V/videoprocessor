# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""N1 private-copy checker (doc 124 s2.2; refs/126 s4; refs/122 s9).

Usage: python -I tools/check_private_copies.py [--strict] [--json] [--root PATH] [--update-baseline]

Every consumer of a declared skeleton product (src/VP-V/core/Products.h) must read it through the skeleton
accessor. This tool finds three things, comments stripped, owner scope by FILE (never by folder: the matcher
global search hides inside the motion owner folder, X1):

  a  private copy     a producer / recomputation signature outside the product owner files (sites D1-D6, X1-X7)
  c  owner no-publish a call of an owner compute (GrainSplit::Compute, BandFromBase::Blur, HalfLuma::*, CellTrust)
                      OUTSIDE the owning folder, in a file with no publish / Acquire / Seal evidence (refs/126 s1.3)
  d  register         RegisterOwnerFill / RegisterCpuLiveCompute called outside the owning folders
  moved               <site>~moved: a seeded copy signature found in a file other than the seeded ones
  b  declared-unread  a ConsumerRow in ProductCatalog.h that declares a product read, while no source file in the
                      row module folder references that product accessor (X8: the declaration is a lie)
  t  test copy        (tests folders only; W6 fix B2, coordinator 11-29) a function defined in a VP-V test file with the
                      same name and a near-identical body as a function of a Bill test project (src/VideoProcessor-Test,
                      -ConfigTests, -BetaTests). Allowed only when declared in tools/private_copies_declared.json (file,
                      symbol, origin file:symbol, reason, decision); an undeclared copy is a violation. The product rules
                      a / c / d / b stay production-only: test oracles legitimately name the product signatures.

Ratchet: tools/private_copies_baseline.json holds the allowed hit count per (rule, site, file) with a reason and a
refs id. A count may only shrink; --strict exits 1 on any rise, any new (rule, site, file), or a seeded site
(D1-D6, X1-X8) that detects nothing while the baseline still lists it (a blind checker). Exit 0 ok, 1 violation,
2 usage / IO error. Adding or raising an entry needs the coordinator approval (rule 21 style).
"""
import argparse
import json
import os
import re
import sys

SCAN_ROOTS = ["src/VP-V", "shaders"]
SKIP_DIRS = {"tests", "VideoProcessor-Test", "3rdparty", "x64", "fixtures", ".git", "Debug", "Release"}
EXTS = (".h", ".hpp", ".cpp", ".cc", ".cxx", ".inl", ".glsl", ".hlsl", ".comp", ".frag", ".fx")
BASELINE = "tools/private_copies_baseline.json"
_M = "src/VP-V/modules/"

# Rule a sites. id, product (Products.h enum name), regex over comment-stripped code (raw: raw text),
# only = restrict to these files (None: every scanned file), owner = files where the symbol is legitimate.
SITES = [
    {"id": "D1", "product": "kP10GrainSplit", "refs": "122 s9 D1",
     "what": "TD private grain guard / EMA of the grain",
     # 15b A5: m_prevGin / ema[7] deleted by 15b A4 (GrainSplit::Guard); scalar `double guard` readout is not a private EMA.
     "re": r"\bm_prevGin\b|\bema\[7\]",
     "wide": r"\bm_prevGin\b",
     "only": [_M + "repair/temporal_detail/TemporalDetailModel.h"]},
    {"id": "D2", "product": "kP2VectorPair", "refs": "122 s9 D2",
     "what": "OpticalFlowTrust::CellTrust computed outside the engine (memo reads via FlowView::CellTrust are the shared product); "
             "overlaps rule c C-trust (folder scope), both kept",
     # gate-15a-D2: the qualified call plus the alias forms (an unqualified CellTrust( after `using namespace` / an alias).
     "re": r"\bOpticalFlowTrust::CellTrust\s*\(|\busing\s+namespace\s+OpticalFlowTrust\b|\bnamespace\s+\w+\s*=\s*OpticalFlowTrust\b",
     "owner": [_M + "motion/estimation/VectorEngine.cpp", _M + "motion/estimation/OpticalFlowTrust.h",
               _M + "motion/estimation/VectorEngineInterface.h"]},
    {"id": "D3", "product": "kP2VectorPair", "refs": "122 s9 D3",
     "what": "a second caller of the output-domain search (private copy of the sigma-delta's own vector search)",
     # gate-15a-D3-ditherVectorsOwn / -l1Available: all four search functions; owner scope by FILE (not motion/estimation/).
     "re": r"\bOutputDomainSearch::(Glsl|LumaQuarterPassGlsl|LumaCoarsePassGlsl|BlockSearchPassGlsl)\s*\(",
     "owner": [_M + "motion/estimation/fallback/OutputDomainSearchGlsl.h", _M + "output/dither/VpShaderInclude.h"]},
    {"id": "D3s", "product": "kP2VectorPair", "refs": "122 s9 D3",
     "what": "an own output-domain search pass (SAVE MV / LUMAQ / LUMAC) outside the motion module", "raw": True,
     # gate-15a-D3s: every scanned file (shaders AND src/VP-V headers: the passes live as C++ raw strings), owner by file.
     "re": r"^\s*//!SAVE\s+(MV|LUMAQ|LUMAC)\b",
     "owner": [_M + "motion/estimation/fallback/OutputDomainSearchGlsl.h"]},
    {"id": "D4", "product": "kP8CameraLabels", "refs": "122 s9 D4",
     "what": "camera labels read a field other than the P7 pool entry's fit field (CameraLink::FitEntryOf)",
     # gate-15a-D4 RETARGET (unseeded): any second field read in the label fill / producer files. NO wide: FlowOf / SeedFieldOf
     # are legitimate in CameraExtension.cpp.
     "re": r"\bm_link\.FieldOf\s*\(|\bVerifiedField\b|\bLiveFrom\s*\(|\b(?:Camera)?SeedFieldOf\s*\(|\b(?:Camera)?FlowOf\s*\(|(\.|->)\s*Field\s*\(\s*\)"
           r"|\bP3FieldSet\b|\bAcquire\s*\(\s*(VpSkeleton::)?kP3AnalysisField",
     "only": [_M + "motion/estimation/global_model/link/CameraLabelFill.cpp", _M + "motion/estimation/global_model/link/CameraLabelFill.h",
              _M + "motion/estimation/global_model/link/CameraLabelProducer.cpp",
              _M + "motion/estimation/global_model/link/CameraLabelProducer.h"]},
    {"id": "D5", "product": "kP13SourceRing", "refs": "122 s9 D5",
     "what": "producer CPU luma decode (code >> 6) / GPU row upload shift",
     # CHK-SHIFT-AXISFRAC: `>> kAxisFractionBits` (AnalysisAxis10.h, = 6) is the same decode as `>> 6`
     "re": r">>\s*6\b|>>\s*(?:[\w:]*::)?kAxisFractionBits\b|<<\s*(view\.)?(msbShift|shift)\b",
     # gate-15c-D5 (b), lead 2 ruling: a private MSB-align shift anywhere outside the one owner law (LaneInterfaces.h MsbAlign)
     # is D5~moved. Not `>>\s*6\b` (UTF-8 in nets/NetJson.h, the EngineLumaGpu.hlsl owner unit).
     "wide": r"<<\s*(\w+(\.|->))?msbShift\b",
     "owner": ["src/VP-V/core/LaneInterfaces.h"],
     # gate-15c-D5 (a): + the producer's planar16 private CPU luma decode (MotionAheadProducer.cpp:64, 102b MAP-RGB-LUMA-PROXY).
     "only": [_M + "input/source_analysis/VpFrameAnalysis.cpp", _M + "input/source_analysis/lane/LaneGpuProducts.cpp",
              _M + "motion/estimation/MotionAheadProducer.cpp"]},
    {"id": "D6", "product": "kP13SourceRing", "refs": "122 s9 D6 / doc 91 D C9",
     "what": "C9 producer own RGB / full-range luma decode (named exception until EPE is compared)",
     "re": r"\bSamplerCodesAreFullRange\b|\bfullRangeYuv\b|\bCodesFullRange\b",
     "wide": r"\bSamplerCodesAreFullRange\b",
     "only": [_M + "input/source_analysis/VpFrameAnalysis.cpp"]},
    {"id": "X1", "product": "kP2VectorPair", "refs": "126 s4 X1",
     "what": "matcher D1 global search inside the motion owner folder (file-level scope)",
     "re": r"global[_ ]?motion|\bFlowGlobal\b|\bengineGlobal\b", "ic": True,
     "only": [_M + "motion/estimation/matcher/DejudderWarp.cpp", _M + "motion/estimation/matcher/DejudderWarp.h"]},
    {"id": "X2", "product": "kP4SourceStats", "refs": "126 s4 X2",
     "what": "private cut / fade judge (kCutShare, kFadeStepShare) in DP and TR",
     "re": r"\bkCutShare\b|\bkFadeStepShare\b",
     "wide": r"\bkCutShare\b|\bkFadeStepShare\b",
     "only": [_M + "repair/texture_restore/DetailPulse.h", _M + "repair/texture_restore/DetailPulse.cpp",
              _M + "repair/texture_restore/TextureRestore.h", _M + "repair/texture_restore/TextureRestore.cpp"]},
    {"id": "X3", "product": "kP11RegionBlockStats", "refs": "126 s4 X3",
     "what": "TR STATS pass / DP tile energies recomputed (private block statistics)",
     "re": r"\bSTATS_HEADER\b|\bSTATS_BODY\b|\btileEnerg\w*",
     "only": [_M + "repair/texture_restore/TextureRestore.cpp", _M + "repair/texture_restore/DetailPulse.cpp"]},
    {"id": "X4", "product": "kP10GrainSplit", "refs": "126 s4 X4",
     "what": "debander own grain split (SPLIT_TENSOR_BODY)",
     "re": r"\bSPLIT_TENSOR_BODY\b",
     "wide": r"\bSPLIT_TENSOR_BODY\b",
     "only": [_M + "repair/deband/VpDebander.cpp"]},
    {"id": "X5", "product": "kP11RegionBlockStats", "refs": "126 s4 X5",
     "what": "adaptive downscale own Sobel / Laplacian maps (MEASURE_BODY region statistics)",
     # gate-15c-X5: the real copy is the .cpp MEASURE_BODY (body signatures, not the symbol alone); the .h settings lines were FP.
     # wide = the body signatures only (DetailPulse.cpp has its own MEASURE_BODY / FAST_MEASURE_BODY symbol).
     "re": r"\bMEASURE_BODY\b|\blength\(vec2\(gx,\s*gy\)\)|abs\(4\.0 \* e - b - d - f - h\)",
     "wide": r"\blength\(vec2\(gx,\s*gy\)\)|abs\(4\.0 \* e - b - d - f - h\)",
     "owner": [_M + "input/source_analysis/regions/BusyEdgeGlsl.h"],
     "only": [_M + "scaling/output/AdaptiveDownscale.cpp"]},
    {"id": "X6", "product": "kP11RegionBlockStats", "refs": "126 s4 X6",
     "what": "source-resolution detector own flat-block test",
     "re": r"\bhi\s*-\s*lo\s*<=\s*flat\b|\bflat\s*=",
     "only": [_M + "input/source_analysis/SourceResolutionDetector.cpp"]},
    {"id": "X7", "product": "kP10GrainSplit", "refs": "126 s4 X7",
     "what": "TD own grain split when the shared one does not fit",
     # 15b A5 (coreplan-C10-15b:31): TD's private Splitter is deleted; GrainSplit::Gpu::CheckFit is only a reader fit check.
     # Wave P1b: legacy TemporalDetailGpu.cpp retired; scan all production files directly for any reintroduced "own grain split".
     "re": r"\bown grain split\b", "raw": True},
]

# Rule c (refs/126 s1.3): a call of an owner compute symbol OUTSIDE the owning folder, in a file that shows no
# publish / Acquire path, computes a shared result privately. Owner scope is the owning FOLDER here; rule a is file-level.
OWNER_COMPUTE = [
    {"id": "C-grain", "product": "kP10GrainSplit", "sym": r"\bGrainSplit::Compute\s*\(",
     "owner": _M + "repair/grain_split/"},
    {"id": "C-band", "product": "kP10GrainSplit", "sym": r"\bBandFromBase::Blur\s*\(",
     "owner": _M + "repair/grain_split/"},
    {"id": "C-halfluma", "product": "kP1HalfLuma", "sym": r"\bHalfLuma::(Box4|FinishP1|FinishEngine8|MeanF|QuarterEngine8)\b",
     "owner": _M + "input/source_analysis/lane/"},
    {"id": "C-trust", "product": "kP2VectorPair", "sym": r"\bOpticalFlowTrust::CellTrust\s*\(",
     "owner": _M + "motion/estimation/"},
]
# 15b A5: CPU reference oracles and the P10 CPU twin. Exempted from rule c ONLY inside the named function of
# their own file, AND guarded by an automated scan proving zero non-test callers outside that file.
ORACLE = [
    {"site": "C-grain", "file": _M + "input/source_analysis/regions/RegionEvidence.h",
     "def": r"\binline\s+GrainProduct\s+ComputeGrain\s*\(",
     "sym": r"\bComputeGrain\s*\(|\bComputeFrame\s*\(", "product": "kP10GrainSplit",
     "what": "CPU reference oracle (RegionEvidence::ComputeGrain / ComputeFrame)"},
    {"site": "C-grain", "file": _M + "repair/temporal_detail/TemporalDetailModel.h",
     "def": r"\binline\s+Analysis\s+Analyse\s*\(",
     "sym": r"\bDetail::Analyse\s*\(", "product": "kP10GrainSplit",
     "what": "CPU reference oracle (TemporalDetail::Detail::Analyse)"},
    {"site": "C-grain", "file": _M + "scaling/chroma_upscale/ChromaCfl.h",
     "def": r"\binline\s+Result\s+Upsample\s*\(",
     "sym": r"\bChromaUpscale::Upsample\s*\(", "product": "kP10GrainSplit",
     "what": "CPU reference oracle (ChromaUpscale::Upsample)"},
    {"site": "C-halfluma", "file": _M + "repair/grain_split/GrainSplit.h",
     "def": r"\binline\s+Plane\s+V3Half\s*\(",
     "sym": r"\bV3Half\s*\(", "product": "kP1HalfLuma",
     "what": "P10 CPU twin (GrainSplit::V3Half calling U3 HalfLuma::MeanF)"},
]
PUBLISH = re.compile(r"\b(Publish\w*|Acquire\s*\(|RegisterOwnerFill|SealProduct|Seal\s*\(|SetProduct\w*|StoreProduct\w*)")
# Rule d: the live-fill registration is made only from the owning folders (skeleton wiring and the producers).
REGISTER_SYM = re.compile(r"\b(RegisterOwnerFill|RegisterCpuLiveCompute)\b")
REGISTER_OWNERS = ("src/VP-V/core/", _M + "control/skeleton/", _M + "input/source_analysis/", _M + "motion/estimation/",
                   _M + "repair/grain_split/")

_PRODUCT_ROW = re.compile(r'\{\s*(k[A-Za-z0-9_]+)\s*,\s*"([^"]+)"\s*,[^,]*,\s*"([^"]*)"\s*\}')


def registration_owner_folders(root):
    """REGISTER_OWNERS plus the folders ProductRows() of ProductCatalog.h declares for the products (rule d). The catalog is
    the one place that says where each product lives, so a product whose owner is outside the fixed list (P13 SourceRing:
    input/capture) is recognised from its row. Rows marked 'reserved' have no producer and add nothing."""
    out = list(REGISTER_OWNERS)
    p = os.path.join(root, "src/VP-V/core/ProductCatalog.h")
    if os.path.isfile(p):
        for m in _PRODUCT_ROW.finditer(strip_comments(read(p))):
            if m.group(3).strip().lower().startswith("reserved"):
                continue
            folder = m.group(2).split()[0].strip("/")
            if folder and not folder.startswith(".."):
                f = _M + folder + "/"
                if f not in out:
                    out.append(f)
    return tuple(out)


# Rule b: product -> accessor regex (a consumer reads the product through one of these).
ACCESSOR = {
    "kP0RebaseDecision": r"Acquire\(\s*(VpSkeleton::)?kP0RebaseDecision|RebaseOwnerFills|DecisionOf",
    "kP6EntranceAhead": r"Acquire\(\s*(VpSkeleton::)?kP6EntranceAhead|OwnedEntranceOf|RebaseOwnerFills",
    "kP10GrainSplit": r"Acquire\(\s*(VpSkeleton::)?kP10GrainSplit|GrainSplit::Gpu|\bgrain\.(Gpu|Cpu)\b|GrainPlane|GrainSplit::View|ViewGlsl|\bgrainSplit\b|\bparams\.grain\b",
    "kP11RegionBlockStats": r"RegionBlockStats|\bblockStats\b|\bregionBlock\w*",
    "kP12LightLevel": r"LightLevel|\blightLevel\b",
    "kP13SourceRing": r"SourceRing|\bsourceRing\b|SourceFrameView",
    "kP3AnalysisField": r"AnalysisField|\banalysisField\b",
    "kP4SourceStats": r"SourceStats|\bsourceStats\b",
    # gate-15a-X8-row13-P2: + the engine-view reads of the producer's pair. NOT the MotionAhead::Flow type (a private producer
    # constructing its own Flow would satisfy the accessor).
    "kP2VectorPair": r"VectorPair|\bP2\b|MotionIntent|\bSetExternalFlow\s*\(|\b(?:Camera)?FlowOf\s*\(|\b(?:Camera)?SeedFieldOf\s*\(|\bFlowView\b",
    "kP1HalfLuma": r"HalfLuma",
}
_ENUM_RE = re.compile(r"\b(k[A-Z]\w+)\b")

# Rule b owner edges (gate-15a-X8-row14-P2): a row that is the PRODUCER of a product it declares (the live-fill ownership edge)
# reads nothing through an accessor; it writes. An edge excuses ONLY that exact (row id, product) pair, never the row's other
# products, and holds only if the file is a member of the row folder, lies under the product's ProductRows owner folder and the
# writer regex matches its comment-stripped code (the computed result is published); otherwise the X8 hit is emitted.
OWNER_EDGES = {
    (14, "kP2VectorPair"): {"file": _M + "motion/estimation/MotionAheadProducer.cpp",
                            "writer": r"\bslot->Publish\s*\([^;]*,\s*flow\s*(?:,[^;]*)?\)\s*;"},
}


# Rule b view reads (C7; gate-15c-X8-rows0-1-P4 and the rows 2 / 11 gates): a call-site form that is too broad for ACCESSOR is
# accepted ONLY for a (row, product) whose ConsumerFlags entry in ProductCatalog.h is ViewIsActual / ExternalView (NotRead /
# NotYetConsumed never excuse), matched in that row's folder; with note_file, only in a member file whose path ends with a file
# path the flag note names.
VIEW_ACCESSOR = {
    # gate-15c-X8-rows0-1-P4 + O#5 M5 (row 8 SourceIdPipeline.h sample.apl = in.apl fed from P4 via SourceResolutionMonitor).
    "kP4SourceStats": {"re": r"\bSceneRestartOf\s*\(\s*params\.sequence\b|\bsample\.apl\s*=\s*in\.apl\b"},
    # gate-15c-X8-row11-P13: narrowed to the Apply signature taking the source pl_frame, and only in the file the flag note names.
    "kP13SourceRing": {"re": r"\bApply\s*\([^)]*const pl_frame&\s*source\b", "note_file": True},
    # gate-15c-X8-row2-P3-r2 + 15d J4 (rows 4, 9): narrowed to exact view bindings, only in the file the flag note names
    # (VpDebander.cpp, DejudderExtrasPresent.cpp, SigmaDeltaVectors.h).
    "kP3AnalysisField": {"re": r"\bparams\.field\b|\bmotion\.field\s*=\s*warpField\b|\bpl_mpv_user_shader_set_texture\s*\([^,]+,\s*\"VPVEC\"",
                         "note_file": True},
}
VIEW_KINDS = ("ViewIsActual", "ExternalView")
_FLAG_RE = re.compile(r'\{\s*uint16_t\(\s*kCatalogConsumerIdBase\s*\+\s*(\d+)\s*\)\s*,\s*(k\w+)\s*,\s*FlagKind::(\w+)\s*,'
                      r'\s*"([^"]*)"\s*,\s*"([^"]*)"')
_NOTE_FILE = re.compile(r"[\w./-]+\.(?:h|hpp|cpp|inl)\b")


def consumer_flags(root):
    """{(row id, product): (kind, note)} from the kCatalogConsumerIdBase + N entries of ConsumerFlags() in ProductCatalog.h."""
    out = {}
    p = os.path.join(root, "src/VP-V/core/ProductCatalog.h")
    if os.path.isfile(p):
        for m in _FLAG_RE.finditer(strip_comments(read(p))):
            out[(int(m.group(1)), m.group(2))] = (m.group(3), m.group(5))
    return out


def product_owner_folders(root):
    """{product: 'src/VP-V/modules/<folder>/'} from ProductRows() of ProductCatalog.h (rows marked 'reserved' are skipped)."""
    out = {}
    p = os.path.join(root, "src/VP-V/core/ProductCatalog.h")
    if os.path.isfile(p):
        for m in _PRODUCT_ROW.finditer(strip_comments(read(p))):
            if m.group(3).strip().lower().startswith("reserved"):
                continue
            folder = m.group(2).split()[0].strip("/")
            if folder and not folder.startswith(".."):
                out.setdefault(m.group(1), _M + folder + "/")
    return out


def strip_comments(text):
    out, i, n, blk = [], 0, len(text), False
    while i < n:
        c = text[i]
        if blk:
            if text.startswith("*/", i):
                blk, i = False, i + 2
            else:
                out.append("\n" if c == "\n" else " ")
                i += 1
        elif text.startswith("/*", i):
            blk, i = True, i + 2
        elif text.startswith("//", i):
            while i < n and text[i] != "\n":
                i += 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def iter_files(root):
    for sr in SCAN_ROOTS:
        base = os.path.join(root, sr)
        for d, dirs, files in os.walk(base):
            dirs[:] = [x for x in dirs if x not in SKIP_DIRS]
            for f in files:
                if f.lower().endswith(EXTS):
                    p = os.path.join(d, f)
                    yield os.path.relpath(p, root).replace("\\", "/"), p


def read(p):
    with open(p, "r", encoding="utf-8", errors="replace") as fh:
        return fh.read()


def products_enum(root):
    p = os.path.join(root, "src/VP-V/core/Products.h")
    names = set()
    if os.path.isfile(p):
        t = strip_comments(read(p))
        for m in re.finditer(r"\benum\b[^{]*\{([^}]*)\}", t):
            for n in re.finditer(r"\b(k[A-Z]\w*)\b", m.group(1)):
                names.add(n.group(1))
    return names


def consumer_rows(root):
    """[(id, name, folder, [declared products])] parsed from the MakeRow calls of ProductCatalog.h."""
    p = os.path.join(root, "src/VP-V/core/ProductCatalog.h")
    rows = []
    if not os.path.isfile(p):
        return rows
    t = strip_comments(read(p))
    for m in re.finditer(r'MakeRow\(\s*(\d+)\s*,\s*"([^"]*)"\s*,\s*"([^"]*)"\s*,[^{]*\{([^}]*)\}', t):
        rows.append((int(m.group(1)), m.group(2), m.group(3), _ENUM_RE.findall(m.group(4))))
    return rows


def scan(root):
    """-> list of findings {rule, site, file, line, text, product}."""
    hits = []
    files = dict(iter_files(root))
    cache = {}

    def code(rel, raw=False):
        k = (rel, raw)
        if k not in cache:
            t = read(files[rel])
            cache[k] = t if raw else strip_comments(t)
        return cache[k]

    for s in SITES:
        rx = re.compile(s["re"], re.IGNORECASE if s.get("ic") else 0)
        for rel in (s.get("only") or list(files)):
            if rel not in files or rel in s.get("owner", []):
                continue
            for ln, line in enumerate(code(rel, s.get("raw", False)).split("\n"), 1):
                if rx.search(line):
                    hits.append({"rule": "a", "site": s["id"], "file": rel, "line": ln,
                                 "text": line.strip()[:110], "product": s["product"]})
    for st in SITES:
        if not st.get("wide") or not st.get("only"):
            continue
        rx = re.compile(st["wide"])
        for rel in files:
            if rel in st["only"] or rel in st.get("owner", []):
                continue
            for ln, line in enumerate(code(rel).split(chr(10)), 1):
                if rx.search(line):
                    hits.append({"rule": "a", "site": st["id"] + "~moved", "file": rel, "line": ln,
                                 "text": "copy found outside the seeded file: " + line.strip()[:80], "product": st["product"]})
    oracle_by_key = {}
    for oc in ORACLE:
        oracle_by_key.setdefault((oc["site"], oc["file"]), []).append(re.compile(oc["def"]))
    for o in OWNER_COMPUTE:
        rx = re.compile(o["sym"])
        for rel in files:
            if rel.startswith(o["owner"]):
                continue
            lines = code(rel).split(chr(10))
            odefs = oracle_by_key.get((o["id"], rel), [])
            for ln, line in enumerate(lines, 1):
                if rx.search(line):
                    if PUBLISH.search(chr(10).join(lines[max(0, ln - 7):ln + 6])):
                        continue   # the result goes to a publish / Acquire path within the statement window
                    if odefs and any(d.search(chr(10).join(lines[max(0, ln - 35):ln])) for d in odefs):
                        continue   # 15b A5: inside a listed CPU reference oracle / CPU twin (guarded below for 0 prod callers)
                    hits.append({"rule": "c", "site": o["id"], "file": rel, "line": ln,
                                 "text": "owner compute outside its folder, no publish path: " + line.strip()[:80],
                                 "product": o["product"]})
    # 15b A5: prove every listed CPU reference oracle / CPU twin has zero non-test production callers outside its own file.
    for oc in ORACLE:
        rx = re.compile(oc["sym"])
        for rel in files:
            if rel == oc["file"]:
                continue
            for ln, line in enumerate(code(rel).split(chr(10)), 1):
                if rx.search(line):
                    hits.append({"rule": "c", "site": "C-oracle", "file": rel, "line": ln,
                                 "text": "non-test caller of CPU reference oracle (" + oc["what"] + "): " + line.strip()[:80],
                                 "product": oc["product"]})
    reg_owners = registration_owner_folders(root)
    for rel in files:
        if REGISTER_SYM.search(code(rel)) and not rel.startswith(reg_owners):
            ln = next(i for i, l in enumerate(code(rel).split(chr(10)), 1) if REGISTER_SYM.search(l))
            hits.append({"rule": "d", "site": "REG", "file": rel, "line": ln,
                         "text": "live-fill registration outside the owning folders", "product": "-"})
    owners = product_owner_folders(root)

    def owner_edge_holds(rid, pr, members):
        e = OWNER_EDGES.get((rid, pr))
        if not e:
            return False
        own = owners.get(pr)
        return bool(e["file"] in members and own and e["file"].startswith(own) and re.search(e["writer"], code(e["file"])))

    flags = consumer_flags(root)

    def view_read_holds(rid, pr, members):
        va, fl = VIEW_ACCESSOR.get(pr), flags.get((rid, pr))
        if not va or not fl or fl[0] not in VIEW_KINDS:
            return False
        cand = members
        if va.get("note_file"):
            named = _NOTE_FILE.findall(fl[1])
            cand = [r for r in members if any(r.endswith("/" + n) for n in named)]
        return any(re.search(va["re"], code(r)) for r in cand)

    for rid, name, folder, prods in consumer_rows(root):
        fdir = "src/" + folder
        members = [r for r in files if r.startswith(fdir + "/")] or [r for r in files if r.startswith(fdir)]
        if not members:
            hits.append({"rule": "b", "site": "X8", "file": fdir, "line": 0, "product": "-",
                         "text": "row %d '%s': module folder absent, its declared reads cannot be matched to any code" % (rid, name)})
            continue
        blob = "\n".join(code(r) for r in members)
        for pr in prods:
            acc = ACCESSOR.get(pr)
            if acc and not re.search(acc, blob) and not owner_edge_holds(rid, pr, members) \
                    and not view_read_holds(rid, pr, members):
                hits.append({"rule": "b", "site": "X8", "file": fdir, "line": 0, "product": pr,
                             "text": "row %d '%s' declares %s but no file reads it" % (rid, name, pr)})
    return hits


# Rule t (W6 fix B2): copies of Bill's test helpers inside VP-V test files.
DECLARED = "tools/private_copies_declared.json"
BILL_TEST_ROOTS = ["src/VideoProcessor-Test", "src/VideoProcessor-ConfigTests", "src/VideoProcessor-BetaTests"]
VPV_TEST_ROOT = "src/VP-V"
T_MIN_BODY = 40          # normalised body characters: shorter bodies (one-line forwarders) are too generic to call copies
T_SIMILARITY = 0.90      # difflib ratio of the normalised bodies
_T_KEYWORDS = {"if", "for", "while", "switch", "catch", "return", "sizeof", "decltype", "static_assert", "TEST_METHOD",
               "TEST_CLASS", "TEST_CLASS_INITIALIZE", "TEST_CLASS_CLEANUP", "TEST_METHOD_INITIALIZE", "TEST_METHOD_CLEANUP",
               "BEGIN_TEST_METHOD_ATTRIBUTE", "END_TEST_METHOD_ATTRIBUTE", "TEST_METHOD_ATTRIBUTE", "Q_OBJECT", "main"}
_T_DEF = re.compile(r"(?:^|(?<=[;}\n]))[ \t]*(?:template\s*<[^;{}]*>\s*)?(?:(?:static|inline|constexpr|virtual|explicit)\s+)*"
                    r"[A-Za-z_][\w:<>,\*& \t]*?[ \t\*&]([A-Za-z_]\w*)\s*\(([^;{}()]*(?:\([^;{}()]*\)[^;{}()]*)*)\)\s*"
                    r"(?:const\s*)?(?:noexcept\s*)?(?:->\s*[\w:<>\s\*&]+)?\{", re.M)


def _is_vpv_test(rel):
    if not rel.startswith(VPV_TEST_ROOT + "/"):
        return False
    return "/tests/" in rel or rel.endswith(("Tests.cpp", "Test.cpp", "Tests.inl", "Test.inl", "Tests.inc", "Test.inc"))


def _test_files(root, roots):
    for sr in roots:
        base = os.path.join(root, sr)
        for d, dirs, files in os.walk(base):
            dirs[:] = [x for x in dirs if x not in {"x64", ".git", "Debug", "Release", "3rdparty"}]
            for f in files:
                if f.lower().endswith((".cpp", ".h", ".hpp", ".inl", ".inc")):
                    p = os.path.join(d, f)
                    yield os.path.relpath(p, root).replace("\\", "/"), p


_CPP_LIT = re.compile(
    r'(?:u8|[uUL])?R"([^()\s\\]{0,16})\([\s\S]*?\)\1"'
    r'|"(?:[^"\\\n]|\\.)*"'
    r"|(?<![0-9A-Za-z_])(?:u8|[uUL])?'(?:\\(?:[0-7]{1,3}|x[0-9A-Fa-f]+|u[0-9A-Fa-f]{4}|U[0-9A-Fa-f]{8}|.)|[^'\\\n]){1,4}'"
)


def _strip_strings(text):
    """Raw string, string and char literal contents blanked (lengths and newlines kept), so braces inside literals do not
    upset the body matcher and C++14 digit separators (1'000) are left untouched."""
    def _blank(m):
        s = m.group(0)
        if s.endswith("'"):
            q = s.index("'")
            return s[:q + 1] + " " * (len(s) - q - 2) + "'"
        return '"' + re.sub(r"[^\r\n]", " ", s[1:-1]) + '"'
    return _CPP_LIT.sub(_blank, text)


def function_defs(text):
    """[(name, normalised body, line)] of the function definitions in comment-stripped C++ text (brace-matched bodies)."""
    out = []
    plain = _strip_strings(text)
    for m in _T_DEF.finditer(plain):
        name = m.group(1)
        if name in _T_KEYWORDS:
            continue
        start = m.end() - 1
        depth, i, n = 0, start, len(plain)
        while i < n:
            ch = plain[i]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        body = re.sub(r"\s+", " ", text[start:i + 1]).strip()
        out.append((name, body, plain.count("\n", 0, m.start(1)) + 1))
    return out


def load_declared(root):
    p = os.path.join(root, DECLARED)
    return json.loads(read(p)) if os.path.isfile(p) else {"declared": []}


def scan_test_copies(root):
    """-> list of rule-t findings {rule, site, file, line, symbol, origin, ratio}."""
    import difflib
    bill = {}
    for rel, p in _test_files(root, BILL_TEST_ROOTS):
        for name, body, ln in function_defs(strip_comments(read(p))):
            if len(body) >= T_MIN_BODY:
                bill.setdefault(name, []).append((rel, body, ln))
    hits = []
    for rel, p in _test_files(root, [VPV_TEST_ROOT]):
        if not _is_vpv_test(rel):
            continue
        for name, body, ln in function_defs(strip_comments(read(p))):
            if len(body) < T_MIN_BODY or name not in bill:
                continue
            best = None
            for orel, obody, oln in bill[name]:
                if body == obody:
                    r = 1.0
                else:
                    sm = difflib.SequenceMatcher(None, body, obody, autojunk=False)
                    if sm.real_quick_ratio() < T_SIMILARITY or sm.quick_ratio() < T_SIMILARITY:
                        continue
                    r = sm.ratio()
                if best is None or r > best[0]:
                    best = (r, orel, oln)
            if best and best[0] >= T_SIMILARITY:
                hits.append({"rule": "t", "site": "T-copy", "file": rel, "line": ln, "symbol": name,
                             "origin": "%s:%d" % (best[1], best[2]), "ratio": round(best[0], 3), "product": "-",
                             "text": "copy of Bill test helper %s (%s, similarity %.2f)" % (name, best[1], best[0])})
    return hits


def _origin_file(origin):
    """Path portion of a rule-t origin string ('<path>:<line> ...' -> '<path>')."""
    return str(origin or "").strip().split(":", 1)[0].strip()


def compare_test_copies(hits, declared):
    """Undeclared copies are violations; duplicate declarations and origin-file mismatches are violations; a declared entry
    with no copy in this tree is reported only (its branch may not have landed yet)."""
    decl = set()
    viol, stale = [], []
    for d in declared.get("declared", []):
        incomplete = False
        for k in ("file", "symbol", "origin", "reason", "decision"):
            val = str(d.get(k, "")).strip()
            if not val or (k == "origin" and not _origin_file(val)):
                viol.append("DECLARED-INCOMPLETE %s:%s lacks %s" % (d.get("file", "?"), d.get("symbol", "?"), k))
                incomplete = True
        if incomplete:
            continue
        key_t = (str(d["file"]).strip(), str(d["symbol"]).strip(), _origin_file(d["origin"]))
        if key_t in decl:
            viol.append("DECLARED-DUPLICATE %s:%s (origin %s) is listed more than once" % key_t)
        else:
            decl.add(key_t)
    seen = set()
    for h in hits:
        k = (h["file"], h["symbol"], _origin_file(h["origin"]))
        seen.add(k)
        if k not in decl:
            viol.append("UNDECLARED-TEST-COPY %s:%s (line %d) copies %s (similarity %.2f): fold it, or declare it with a ruling"
                        % (h["file"], h["symbol"], h["line"], h["origin"], h["ratio"]))
    for k in sorted(decl - seen, key=str):
        stale.append("declared test copy %s:%s (%s) not in this tree (branch not landed, or folded: then delete the entry)" % k)
    return viol, stale


def key(h):
    return "%s|%s|%s" % (h["rule"], h["site"], h["file"] + ("#" + h["product"] if h["rule"] == "b" else ""))


def counts(hits):
    c = {}
    for h in hits:
        c[key(h)] = c.get(key(h), 0) + 1
    return c


def load_baseline(root):
    p = os.path.join(root, BASELINE)
    return json.loads(read(p)) if os.path.isfile(p) else {"entries": []}


def compare(hits, base):
    cur = counts(hits)
    allowed = {e["key"]: e["max_hits"] for e in base.get("entries", [])}
    viol, stale = [], []
    # 15d J4: rule b (declared-unread) has NO ratchet — any b| entry remaining in private_copies_baseline.json fails --strict unconditionally.
    for e in base.get("entries", []):
        if e.get("rule") == "b" or str(e.get("key", "")).startswith("b|"):
            viol.append("RULE-B-BASELINE %s (rule b has no ratchet: delete every b| baseline entry)" % e.get("key", "?"))
    for k, n in sorted(cur.items()):
        if k not in allowed:
            viol.append("NEW %s (%d hits)" % (k, n))
        elif n > allowed[k]:
            viol.append("RISE %s %d > baseline %d" % (k, n, allowed[k]))
    for k, m in allowed.items():
        if k not in cur:
            stale.append("%s (baseline %d, now 0: delete the entry)" % (k, m))
    seeded = {e["site"] for e in base.get("entries", []) if e.get("seed")}
    seen = {h["site"] for h in hits}
    for sid in sorted(seeded - seen):
        viol.append("BLIND seeded site %s detects nothing (checker regressed, or the copy is gone: delete its entries)" % sid)
    return viol, stale


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--root", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
    ap.add_argument("--update-baseline", action="store_true", help="write the CURRENT counts (refuses a rise)")
    a = ap.parse_args(argv)
    root = os.path.abspath(a.root)
    if not os.path.isdir(os.path.join(root, "src")):
        print("no src/ under " + root, file=sys.stderr)
        return 2
    hits = scan(root)
    test_hits = scan_test_copies(root)
    base = load_baseline(root)
    if a.update_baseline:
        old = {e["key"]: e for e in base.get("entries", [])}
        info = {s["id"]: s for s in SITES}
        ents = []
        for k, n in sorted(counts(hits).items()):
            rule, site = k.split("|")[0], k.split("|")[1]
            e = old.get(k) or {"key": k, "rule": rule, "site": site,
                               "refs": info.get(site, {}).get("refs", "126 s4 X8"),
                               "reason": info.get(site, {}).get("what", "declared product read never made, or owner compute without publish"),
                               "seed": site in info}
            if old and k not in old:
                print("refusing to add a new key " + k + " (edit the baseline by hand with the coordinator approval)", file=sys.stderr)
                return 1
            if k in old and n > old[k]["max_hits"]:
                print("refusing to raise " + k, file=sys.stderr)
                return 1
            e["max_hits"] = n
            ents.append(e)
        base["entries"] = ents
        with open(os.path.join(root, BASELINE), "w", encoding="utf-8", newline="\n") as fh:
            json.dump(base, fh, indent=1)
            fh.write("\n")
    viol, stale = compare(hits, base)
    t_viol, t_stale = compare_test_copies(test_hits, load_declared(root))
    viol += t_viol
    stale += t_stale
    if a.json:
        print(json.dumps({"hits": hits, "test_copies": test_hits, "violations": viol, "stale": stale}, indent=1))
    else:
        per = {}
        for h in hits:
            per.setdefault(h["site"], []).append(h)
        for site, hs in sorted(per.items()):
            print("%-7s %3d  %s" % (site, len(hs), ", ".join(sorted({os.path.basename(h["file"]) for h in hs}))[:150]))
        if test_hits:
            print("%-7s %3d  %s" % ("T-copy", len(test_hits),
                                    ", ".join(sorted({h["file"].split("/")[-1] + ":" + h["symbol"] for h in test_hits}))[:150]))
        for v in viol:
            print("VIOLATION " + v)
        for s in stale:
            print("stale " + s)
        print("total %d findings, %d violations" % (len(hits), len(viol)))
    return 1 if (viol and a.strict) else 0


if __name__ == "__main__":
    sys.exit(main())
