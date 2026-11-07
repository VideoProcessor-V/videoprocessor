# Source identity (`input.source_analysis (identity/)`)

Unit: **input** | order: 45 | status: **wired behind `source_id_consensus` (default OFF)** | header-only; the monitor worker runs it, nothing else changes while it is off

## Purpose

Today the classical source-resolution monitor (`input.source_analysis`) decides alone what the delivered source is. This module combines several opinions (voters) into ONE hysteretic answer per field: horizontal and vertical delivered ratio, the player's upscale kernel, the codec family and a quality tier. It also finds adaptive-bitrate (ABR) rendition switches and tells the user once per title when the stream quality dropped. Every file is pure standard-library C++14: no clock, no threads, no Windows. Time is always SOURCE time passed in by the caller.

## Files

- `SourceIdVote.h`: vote types, `Hypothesis`, and the voter adapters. They take plain structs the call site fills from the monitor's snapshot (`ClassicalReading`, `NetReading`), so nothing here includes the monitor.
- `SourceIdConsensus.h`: `Consensus`, `Settings`, `Result`, `Stats`, and `IndicatorPort`.
- `AbrStepDetector.h`: ABR boundary timing from per-frame quality samples.
- `AbrNoticePolicy.h`: the one-time notice and its wording.
- `SourceIdProduct.h`, `FrameQuality.h`, `SourceIdPipeline.h`, `SourceQualityView.h`: the P14 record and holder, the frame-level quality signal, the worker pipeline and the consumer read API (sections below).
- `SourceIdReplay.h`: replays a source-resolution history CSV through the pipeline (section "History CSV and replay").
- `chain/`: the scaling-chain estimator: the pure units (line sampler, polyphase proposer, descale verifier, chain evidence, power probe, latch) and, SID-C2b, the worker (`ChainEstimator`), the CPU-share governor, the evidence log and the status texts; see `chain/README.md`.
- `SourceGeometryProduct.h`: P14g `source_geometry`: the skeleton's framework (wave S2: unit version, 8 B header, size bound, byte order, staleness rule, causes, the readers and the absent placeholder) AND the record content SID-C2a added (record, payload codec, `HeldState`); section "P14g" below. `SourceGeometryView.h`: the type-separated `Latched()` / `Provisional()` read API through the skeleton's `Read()` (shared unit U21).

## Voters and trust

| Voter | Fields | Notes |
|---|---|---|
| ClassicalResolution | AxisH, AxisV | Uniform declared ratio when it is not native, else the per-axis readings. Only voter allowed a safety veto. |
| ClassicalKernel | Kernel | Confidence = agreeing fraction, ramped up over the first fitted votes. |
| BitrateQuality | Quality | Tier from the bitrate reading through `qualityTierEdges`; indirect evidence, trust 0.5. |
| Chain | AxisH, AxisV, Kernel | SID-C2a: the scaling-chain estimator's LATCHED (applied) geometry from the latest sealed P14g record, lag <= 1 evaluation (`SourceIdPipeline.h` `ChainReadingOf`, `SourceIdVote.h` `ChainVote`). A field is voted only when the chain has latched it; the Kernel field only for a VERIFIED kernel with a classical (KernelInverse) equivalent (`ChainKernelToClassical`). AUTHORITY while the consensus is on: see "Chain authority". |
| IdNet | all | Known trust profile held as settings: axes trusted, kernel only at confidence 0.9 or more, codec capped at 0.25, bitrate-tier head ignored (trust 0) until re-validated. |

Each vote carries a confidence per field; weight = confidence x voter trust. The net is event driven, so its maximum evidence age is long (30 s) while the classical voters expire after a few seconds. Stale votes are ignored and reported (`held: stale`), never used.

## Consensus and hysteresis

Votes sit in slots indexed by `VoterId`, so the order of `Submit` calls never matters and every sum runs in a fixed order. Per field, `Evaluate(seq, timeUs)`:

1. Groups fresh votes by equal value (ratios within `ratioTolerance`, others exactly).
2. Takes the heaviest group as the candidate (ties favour the current value, then the lower voter id).
3. If it equals the current value: refresh. Otherwise the change needs support at least `enterSupport` (0.67), weight at least `enterMinWeight`, enough distinct voters (1 when classical votes alone; 2 when two or more voters are fresh), the candidate to persist for `dwellUs` (3 s), and `minHoldAfterChangeUs` (10 s) since the field last changed.
4. Anything else holds the current value with a reason: disagreement, weak evidence, too few voters, dwell, min hold, stale.

A pending candidate is kept while its dissent stays at or below `exitDissent`, a lower bar than entering (hysteresis). A safety veto (detail above the re-based size) sets the voted axes native with no dwell of its own; votes from any other voter cannot veto. SID-B (doc 78 D12): the call site raises the veto only from the classical trackers' SUSTAINED-native state (`Tracker::SustainedNative()`: 3 native readings over 1.5 s), never from one reading, and the veto obeys T_min like every other change.

**T_min.** A field that changed cannot change again within `T_min = max(2 x dwellUs, minHoldAfterChangeUs)` (derived by `Settings::MinTimeBetweenChangesUs()`, no constant of its own; 10 s with the defaults), whatever moved it (a candidate or a veto), except through `Discontinuity()` or a **regime boundary towards native**: the contrary hypothesis (an axis rising, or the veto) has persisted for at least `regimeEvaluations` (3) evaluations after a cut / blank / fade flag (`NoteRegimeFlag`, fed by the pipeline from the QualitySample flags) that came after the field's last change, the hypothesis starting at or after the flag and within one dwell of it. The boundary bypasses T_min only, never the dwell; towards a LOWER ratio nothing bypasses T_min. A held change reads `held: min hold` (`Stats::tMinHolds`); a bypass is counted in `Stats::regimeBypasses`. The monitor feeds the `cut` and `blank` (no informative tile) flags today; no fade source is fed yet (the `fade` flag stays 0).

**Chain authority (SID-C2a).** With the consensus ON the Chain voter is the authority for the fields it votes on (`Settings::chainAuthority`, default true): a NEW chain decision (the chain's value differs from the last one seen) is adopted at once, with no dwell and no T_min of the consensus (the chain latch has its own dwell and T_min, `chain/README.md`), and it raises a rebase request like any axis change (reason `chain latched`). The classical voters decide a field only while the chain does not vote on it (UNKNOWN, ABSTAIN, not latched, record absent or stale), and the status says so ("classical (chain: <state>)"). The classical safety veto stays contrary evidence (its sustained-native rule is unchanged and it obeys T_min): while it is active the chain value is not adopted, and once it lapses the chain value is re-adopted after T_min ("held: min hold" in between). The pipeline stamps a fresh chain vote with the frame's own time (the record's `maxAgeUs` is the judge of freshness, see "P14g"), so `Settings::maxEvidenceAgeUs[Chain]` (10 s) only matters to a caller that submits a chain vote itself; a chain vote older than it is ignored. `chainAuthority=false` makes the chain an ordinary weighted voter (tests).

A pending candidate's dwell restarts when it is held for disagreement (intentional: only a steady candidate latches).

After an ABR boundary (`NoteAbrBoundary`) the dwell is shortened to `abrDwellUs` for `abrWindowUs`, because a rendition switch is sudden.

## ABR step detector

Per analysed frame the call site pushes a `QualitySample` (quality, live delivered ratio, mean luma, blank/cut/fade flags). The detector compares the median quality of a post window with a pre window and needs a step of at least `minStep`, both windows stable (median absolute deviation), enough valid samples, and the new level persisting for `confirmUs`. Blank and fade samples, and samples darker than `darkApl`, are excluded as evidence either way. A step on a cut is a confound: it is emitted only when the delivered ratio stepped with it or it lies on the measured segment grid; otherwise it is counted (`Confounded()`) and dropped. The segment period is MEASURED from two agreeing intervals between accepted steps; `segmentMinUs`/`segmentMaxUs` only judge plausibility. An event carries direction, magnitude, ratio step, confidence, `onGrid` and `cutConfound`.

AV1, VVC and LCEVC switch behaviour (an LCEVC enhancement layer can drop independently of its base, giving a quality step without a resolution step) must be measured on real material; the detector holds no codec-specific constants.

## Notice policy

`NoticePolicy::Consider(event, consensusResult, text)` fires only when notices are enabled, the event is a Drop of enough confidence, the consensus has LATCHED the lower state (quality tier and/or axis ratio went down in that Result, so the drop outlived the dwell: a flicker never latches), and it has not fired for this title key. `NewTitle(key)` re-arms; the call site passes the Indicator's FULL/era counter. The wording never claims an unmeasured cause:

> Stream quality dropped: the player switched to a lower-quality stream. Restarting playback on the player usually brings full quality back.

With measured heights the clause "(about 2160p to 1080p)" is added after "stream". `NoticeDecision` returns a `FallbackCatalog::Decision` with the stable id `abr_quality_drop`.

## Indicator interaction

The central Indicator (resync design 25 A2/A4, package I0) does not exist yet. `IndicatorPort::AdvanceRebase(axis, fromSeq, cause)` is the ONLY way consensus moves a re-base stamp: once per changed axis (0 = H, 1 = V), with cause `ratio`, `kernel` or `veto`. A kernel change re-bases every axis that is currently re-based; a native axis has no kernel to undo. Consensus keeps no private epochs or flags. `Discontinuity(seq)` (FULL: new title or source) returns everything to native/unknown, drops the votes, and emits no stamp, because the Indicator's FULL already bumps both axes.

## Latch and crossfade

Consensus decides WHAT the source is. The source-resolution latch (cut, black, pan, crossfade in source time) still decides WHEN the switch is shown.

## Determinism

Fixed voter slots and group order, no unordered containers, no clock, no random source. Tests compare serialised traces and shuffled submission orders.

## P14, the source identity product (doc 61 section 2.1, D-SID1)

`Products.h` declares `kSourceIdentity` (`p14_source_identity`, CPU, T0, 256 B of system RAM, unit version `SourceIdentity::kUnitVersion` = 1, catalog expectation `kExpectedSourceIdentityUnit`). It is appended last, so every earlier id is unchanged. It is a **HELD-STATE** product with **no live fill**: the consensus is hysteretic (3 s dwell), so recomputing it on the render thread would differ from the worker's answer. Its consumers read it at **lag 1** in the catalog (the latest sealed record with seq <= N), so no consumer can ever be its live-fill owner (a catalog test pins this).

- `SourceIdProduct.h`: the `Record` (axes, kernel, codec class, tier, latched quality and the event-anchored level, per-field reason/confidence/latch flags, the newest ABR event, the notice serial, `rebaseGen[2]`, `consensusGen`, `maxAgeUs`), its fixed little-endian byte codec (`Pack`/`Unpack`, 256 B, another unit version is refused), `HeldState` (the publish/read holder: an 8-record ring, `ReadLatest(seq)` returns the record that was current for an earlier frame) and `RebaseApplier` (render side: each rebase generation reaches the Indicator port exactly once; a new title or discontinuity restarts the generations).
- Stale: `maxAgeUs` is derived from the settings (twice the longest classical vote expiry), never fixed. A stale, absent, unlatched or other-version record means every consumer uses the classical value, visibly (below).
- The graph/doc view: `docs/design/product-graph.md` is regenerated by `ProductCatalogTests` (`VP_WRITE_PRODUCT_GRAPH_DOC=1`).

## P14g, the source geometry product (wave S2 reservation, doc 78 section 6)

`Products.h` declares `kSourceGeometry` (`source_geometry`, id 29, appended after the doc 72 list; CPU, T0, history 1, system RAM, declared 512 B,
unit version `SourceGeometry::kUnitVersion` = 1, catalog expectation `kExpectedSourceGeometryUnit`). Like P14 it is **HELD STATE with no live fill**: the
source-resolution side is the single writer and publishes on each evaluation; a consumer reads the latest SEALED record with seq <= N (a lag >= 1 read);
a record older than `maxAgeUs` (`SourceGeometry::MaxAgeUs`: twice the longest MEASURED evaluation interval, never a fixed rate, saturating; the age is exact
for any clock pair) is stale; a record that states no maximum age yet is "evaluation interval not measured yet" and is never used. Held state is ENFORCED
for P14 and P14g (`ProductDecl::heldState`: lag >= 1 readers only, no live pool). The layout is fixed little-endian of at most 512 B behind a fixed 8 B header
(u16 magic 'G' + unit version, u16 length, u32 reserved; `WriteHeader` / `ReadHeader` check it before any payload byte; `FieldBudgets()` is the doc 78 field
ceiling incl. the effective bandwidth per axis, 311 B + header, pinned by a test; `PutU16/32/64`, `GetU16/32/64`); its fields (per axis the
measured and the applied state, n, N, ratio, phase, kernel and parameters, sharpening, double scaling, confidence; the active area; the coded-raster
class; the reserved chroma chain; geometryGen / appliedGen) are laid out by the source-identity build inside that bound (SID-C2a, below), which bumps the unit version and
the catalog expectation with any layout change. The skeleton (wave S2) holds the id, the catalog row, the catalog readers, the framework above and an ABSENT placeholder
(`PlaceholderEntry()` publishes nothing: the producer of a build without the estimator wired); SID-C2a (below) fills the record.

Provisional readers (catalog rows, all lag-1 held reads): quality_pattern and coding_evidence and temporal detail (one row of the temporal-detail family),
the adaptive scaler, the chroma stage, status. Each has an absent-tested read (`SourceGeometry::Read(consumer, entry, requested, frameSeq, nowUs)`): not
requested (`Requested(consensusOn)`: the geometry is requested while `source_id_consensus` is ON; Shadow and Off ask for nothing) = byte-identical, nothing engaged, no string built; requested with the record
absent / stale / of another unit version / not yet sealed = the delivered raster and the reader's classical form, VISIBLY (`product.source_geometry`, the
reason names the consumer and the cause; `Combine()` is the one decision over every consumer so one reader's recovery cannot release another's entry).

| Reader | Falls back to | Status wording |
|---|---|---|
| quality_pattern, coding_evidence | grid-free evidence | "frame pattern: no source geometry" |
| temporal detail | the delivered raster (levels 3 / 4) | "temporal detail: classical form (source geometry: <cause>)" |
| adaptive scaler, chroma stage | today's behaviour, byte-identical | "<reader>: classical form (source geometry: <cause>)" |
| status | classical only | "Source identity: classical only (<reason>)" |

The shared accessor `identity/SourceGeometryView.h` (type-separated `Latched()` / `Provisional()`) is the source-identity build's and reads through `Read()`.

### The record content (SID-C2a, doc 78 D13/D14)

`SourceGeometryProduct.h` namespace `SourceGeometry` (the chain units and the consensus reach it as `SourceIdentity::Geometry`): behind the skeleton's 8 B header the payload is 371 fixed little-endian bytes (`kPayloadBytes`; header + payload = 379 of the 512 B; `Pack` / `Unpack`; another magic, unit version or length, or an out-of-range enumeration is refused with `kCauseUnitVersion` / `kCauseCorrupt`). Unit version 1: this is the first content of the reservation, so the layout is version 1 (the catalog expectation `kExpectedSourceGeometryUnit` is unchanged). Per axis it carries a MEASURED geometry (the current best, provisional) and an APPLIED geometry (the LATCHED, sticky values): state, n, N, ratio, phase, kernel family + 2 params + kernel index + confidence, sharpening, double scaling, confidence, LLR, reason bits; plus active area, coded-raster class, reserved effective bandwidth and chroma chain fields, `geometryGen` (measured changes), `appliedGen` (latched changes), `evalSeq`, `evalTimeUs`, `maxAgeUs` (= `MaxAgeUs(longest PLANNED evaluation interval)`, 0 = not measured: never used), `costMs`, `streamKey`, `discontinuities`. `Record::Cause(frameSeq, nowUs)` is the skeleton's `CauseOf` over the record's own `Entry`. `HeldState` is the single-writer holder (8-record ring, `ReadLatest(evalSeq <= N)`): it stops at an undecodable newest record and says why (`cause`), it never silently reads an older valid one.

The consumers read ONLY through `SourceGeometryView.h` (U21): `Latched()` (applied values) and `Provisional()` (measured values) return different types; an absent, stale, other-version, corrupt, not-sealed or not-measured record gives the delivered geometry plus the engaged `product.source_geometry` decision from the skeleton's `Read()`, naming the consumer and the cause; `LatchedOf()` is the one definition of which axes carry a claim (Latched or Unstable with a size).

`Pipeline::SetGeometrySource(const Geometry::HeldState*)` (and `Monitor::SetGeometrySource`) names the holder the chain estimator publishes into; with none set nothing changes. Each analysed frame the pipeline reads the latest sealed record with `evalSeq <= the frame's sequence` and uses it only when it is decodable, sealed at or after the era's first sequence (`Pipeline::Discontinuity(seq, key)` sets `GeometryFloor()`: the ring still holds the old LATCHED record until the writer publishes its reset), of this stream key and fresh by ITS OWN `maxAgeUs` (the vote is then stamped with the frame's time, so the consensus's 10 s evidence age never judges a governor-stretched cadence), and submits the Chain vote before `Consensus::Evaluate`. The P14 record flag `kFlagChainVote` says a fresh latched chain vote was submitted, and reason code `Chain` ("chain latched") marks an adoption. In Shadow the chain votes too, so the would-be log lines include chain adoptions while the classical decision stands.

### Chain engage gate (SourceResolutionMonitor, VP-V file; a VP-own behaviour change)

With `source_id_consensus` ON and a fresh geometry record, `AutoFactors` may ADD a re-base for an axis the chain has LATCHED whose kernel is VERIFIED (an applied kernel with a classical inverse: `ChainKernelToClassical` >= 0), whether or not the classical trackers declared it, and only when the consensus (P14) has adopted the chain's ratio (a standing classical veto, or the one-evaluation lag, keeps it from re-basing against the consensus). WHEN stays with the unchanged engage moments (cut, black, low detail, fast pan, else the crossfade after the max wait). "n known, kernel unsure" (or known without an inverse) holds the re-base: the decision text and `Monitor::SourceIdChainHold()` say so once per reason. A chain-latched return to native is immediate (it is the chain latch's own decision). Shadow: the would-be is computed and logged, `AutoFactors` is the classical decision, byte-identical to Off. Off and the Original pathway: inert even with a geometry source set. `Monitor::SetOriginalPathway(true)` (the host's Original selection) FORCES the effective mode to Off whatever `SetSourceIdMode` requested (the request is kept and applies again when the Original pathway is left); the status line reads "Source identity: off (Original pathway)". While the classical uniform path holds a re-base the factors are that uniform one (the gate is still evaluated, so the decision and hold texts stay current); the chain's per-axis value takes over when it ends. A record that is absent, stale, of another version, corrupt or not measured engages the `product.source_geometry` fallback (`Monitor::SourceIdGeometryFallback()`), and the status line adds the chain part: "Source identity: ... | chain: H 1080->2160 lanczos3; V ..." or "| classical (chain: <state or reason>)".

## Chain estimator wiring (SID-C2b)

The monitor owns the `ChainEstimator` (`chain/ChainEstimator.h`), created inert: `Monitor::SetChainEnabled(true)` switches it on (default OFF: nothing runs and every value is byte-identical to before). Enabled, `SetSourceIdMode` Off / Shadow / On drives the estimator's mode, `Frame()` feeds the frame clock and active rectangle, the worker's analysis feeds cuts, blanks and the classical decision, `Discontinuity()` and the analysis gaps feed discontinuities, `SetStreamKey` the era, and the monitor's geometry source is the estimator's own P14g holder. `GeometryView()` returns the latched and provisional geometry on the frame clock; `ChainStatusLine()`, `ChainDetailText()` and `TakeChainNotice()` are the Ctrl+I / Config, Ctrl+Alt+D and one-time-notice texts. The sink "chain" registers with the SourceFrameTap for the renderer found through the existing store registration (`SetChainTap(owner)` is the optional exact form); the status rides on the existing `Describe()` stats line as `Snapshot::chainNote`; `SetChainEvidence(folder, level)` is the setter of `source_id_evidence` (key plumbing waits for P3) and the test / debug switches `VP_SOURCE_ID_CONSENSUS` / `VP_SOURCE_ID_EVIDENCE` are read by the Monitor constructor (`chain/README.md`, Environment).

## Frame-level quality (the signal the ABR detector needed)

`FrameQuality.h` (ONE unit, CPU reference; the worker and the offline evaluation call the same code): `quality = min(delivered resolution term, noise term)`.

- Resolution term: the frame's delivered/native ratio. A rung with fewer lines is upscaled by the player, so a resolution rung drop is a step here.
- Noise term: the flat-area residual noise of the informative tiles against the stream's OWN recent upper level (80th percentile of its last ~60 s). Relative, never an absolute threshold (the NR metrics are weak: tools/eval/findings-streaming.md). A lower rate denoises, so the term falls. A picture with no noise to lose (clean animation, a clean master) abstains: this signal cannot see a rate-only switch there and the detector then reports nothing (measured limit, tools/eval/source_id/RESULTS.md).
- Skeleton note: this is a robust residual-noise estimate for source QUALITY, not a grain layer and not a grain level the grain split owns (P10 is a GPU product sealed per frame; the monitor's tile worker has no lag-0 access to it). It keeps no frame history, only a window of scalar noise values. `tools/check_shared_units.py` may flag the words "noise sigma"; this is the written justification.

## The worker pipeline and the consensus quality

`SourceIdPipeline.h` (called by the monitor worker only): quality sample -> `AbrStepDetector` -> classical votes -> `Consensus::Evaluate` -> notice policy -> `HeldState::Publish`. The Indicator port is a `DeferredIndicatorPort`: rebase requests are recorded as per-axis generations in the record and applied by the render thread (`Monitor::ApplySourceIdRebase`), so the worker never writes the Indicator. The Quality field is the classical smoothed bitrate quality combined with an event-anchored stream LEVEL (1 until an ABR event; a confirmed Drop lowers it by the event's magnitude, a Rise raises it; reset at a discontinuity), so a rendition switch reaches the tier within one dwell (0.5 s after a boundary) and does not drift back while the stream stays low.

## The read API and the consumers (`SourceQualityView.h`)

`View(record, classicalSnapshot, consensusOn, nowUs)` is the ONE way a consumer asks for the source quality. Consensus off: exactly `Snapshot.bitrateQuality` and today's tier mapping (not a fallback). On with a fresh latched record: `quality = min(bitrateQuality, record.level)` and the latched tier. Otherwise the classical value with an engaged `FallbackCatalog` decision `product.source_quality` and the reason, recovering by itself on the next fresh record. `Monitor::QualityView()` builds it from the monitor's own snapshot and record; a consumer's change is one expression: `snap.bitrateQuality` -> `monitor.QualityView().quality`.

| Consumer | Catalog row | Reads | Change at its call site | Fallback wording |
|---|---|---|---|---|
| dither need | `dither need (source quality)` | P14@1 | `DitherNeed(view)` | "dither need: classical quality" |
| deband | `debander (with hold)` | P14@1 | `view.quality` replaces `bitrateQuality` | "deband: classical quality" |
| contrast recovery | `contrast recovery need` | P14@1 | `ContrastRecoveryActive(view)`: off on a clean high-bitrate source | "contrast recovery: classical quality" |
| adaptive scaling | `adaptive downscale (grain map)` | P14@1 | the `bitrate` callback returns `view` | "adaptive scaling: classical quality" |
| detail pulse / texture restore | their rows | P14@1 | allowances via the `EntranceSegment` parameter assembly | "detail pulse / texture restore: classical quality" |
| status | - | P14 | `Monitor::SourceIdStatusLine()` | "Source identity: classical only (<reason>)" |
| temporal detail auto | - | - | moot (TD auto is dropped) | "TD auto: source quality unknown" |

The Bill-file call sites (LVR `snap.bitrateQuality` readers) are NOT edited here (VP-V files only); they are listed for P11 in the package report. The VP-V parameter structs they feed (`EntranceSegment`, `AdaptiveDownscaleStage`, `VpDebander::Strength`) already take the value as a plain number, so the swap is the single expression above.

## Auto engage (SourceResolutionMonitor, VP-V file)

With `source_id_consensus` on and a fresh record, `AutoFactor` / `AutoFactors` engage a lower re-base only for a LATCHED axis, at the consensus's ratio; the classical confidence minimum (`source_resolution_auto_min_confidence`) still applies (consensus can delay, veto or refine an engage, never add one), and the latch / crossfade still decide WHEN. A stale or absent record: the classical decision, with `Monitor::SourceIdGateFallback()` engaged. Off: the worker skips the pipeline and the noise measurement; every decision is unchanged (only a cheap reset on a discontinuity and an uncontended gate lock remain). The history CSV is written in every mode, with the replay columns (the `sid_*` columns empty when off); see "History CSV and replay". Consensus moves only TOWARDS native: the target is never deeper than the classical reading. The consensus safety veto is fed by the classical trackers: it fires when every tracker is back to native with nothing gathered below it on an informative frame. The SRM history CSV carries the `sid_*` columns while the pipeline runs (shadow or on) and the replay columns always.

## Config keys (module side)

- `source_id_consensus` = off | shadow | on (default **off**; shadow after phase A, doc 78 D16): `Monitor::SetSourceIdMode` (`SetSourceIdConsensus(bool)` = on / off). **Shadow** runs the pipeline and the consensus, publishes P14 (record flag `kFlagShadow`) and the CSV `sid_*` columns, logs one "source_id would-be: <field> <from> -> <to> (<reason>, support <s>)" line per consensus change (and a CSV `would_be` row), but `AutoFactor(s)`, `QualityView` and the re-base port use the classical decision, byte-identical to off. Status line "Source identity: shadow (classical decides)". The settings key plumbing (P3 settings mixin, validators, master-page row) is the SID-5 step and waits for P3 / the master page; until then the Monitor setters are the only entry.
- `source_id_abr_notice` = on | off: `Monitor::SetSourceIdNotice`.

## History CSV and replay (SID-B)

`SourceHistoryLog.h/.cpp` (in the parent folder; C++14, Win32 file calls; `Append` only queues rows in a bounded in-memory queue and never waits on the disk, the analysis worker flushes; a failed write or dropped rows are reported once and shown on the status line) writes the SRM history CSV: one session-long file family, appended; at 20 MB (`kDefaultRotateBytes`) it continues in `source-resolution <stamp>-002.csv`, `-003`, ... of the same session (each with the header and a "session continued" row; a row never straddles files); the newest 5 sessions are kept with all their files. Free-text notes are CSV-quoted. The columns after `note` are what the consensus needs: `mode, t_src, seq, frame_ratio_v, frame_ratio_h, detail_above, mixed, blank, cut, fade, apl, axis_x, axis_y, axis_conf, kernel_id, kernel, kernel_votes, kernel_agree, frame_quality, frame_noise, sid_tier, sid_level, sid_ratio_h, sid_ratio_v, sid_reason` (with the older `declared`, `confidence`, `bitrate_quality`, `frame_ratio`). `SourceIdReplay.h` (`SrmReplay::Run`) feeds a file (or the concatenated files of a session) through `Pipeline` in source time, using the recorded frame quality (`Pipeline::Push(in, &quality)`); the same CSV always gives the same trace (`SrmReplay::Trace`). `python -I tools/eval/source_id/replay.py --srm <file>` reads the same files (rotated sessions followed) and prints a SUMMARY (the replay itself is `SrmReplay`). Limits of a replay: CSV values are rounded (`%.4f` ratios, `%.6f` times and frame quality), so a replay can differ from the live run at a threshold edge; a file written with the pipeline off has no `frame_quality` (it defaults to 1.0) - replay files written in shadow or on. Tests: `SourceIdReplayTests` (a committed fixture, `tests/fixtures/srm-history-replay.csv`, and the writer).

## Still to do (call sites outside this module)

1. LVR (Bill file, P11): construct/refresh the setters from the settings; call `ApplySourceIdRebase(indicatorPort)` once per frame; swap the `snap.bitrateQuality` readers (LVR 27075 / 27141 / 27880) to `monitor.QualityView().quality`; show a fired notice (`TakeSourceIdNotice`) through the one-time FallbackStatus notice `abr_quality_drop`; print `SourceIdStatusLine()` on the Ctrl+I line and `Stats` in Ctrl+Alt+D.
2. The Indicator adapter for `IndicatorPort` (`Advance(kRebaseH/V, Cause::RebaseDecision, fromSeq)`) when I0 is wired in the renderer.
3. Later: the ID-net runtime calls `IdNetVote` on its events.

Fallback entry when consensus is off or unavailable: "Source identity: classical only (<reason>)". The measurement plan is in `MEASUREMENT-PLAN.md`; the streaming-suite evaluation in `tools/eval/source_id/` (`make_abr_reels.py`, `replay.py`, `RESULTS.md`).

## Settings

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| `source_id_consensus` | input group (plumbing pending, SID-5: Monitor setter only) | enum | off, shadow, on | off (shadow after phase A, doc 78 D16) | not in Config yet (SID-5, P3 settings mixin) | forced off | "Source identity: off" / "Source identity: shadow (classical decides)" / "Source identity: classical only (<reason>)" / "Source identity: consensus (tier N, level L)"; FallbackCatalog `product.source_quality` | same on all |
| `source_id_abr_notice` | input group (plumbing pending, SID-5) | bool | on, off | on | not in Config yet (SID-5) | forced off | one-time notice `abr_quality_drop` | same on all |

## Tuning (not in Config)

| Name | Meaning | Default |
|---|---|---|
| `SourceIdentity::Settings::chainAuthority` | the Chain voter's latched fields are adopted without dwell (false: an ordinary weighted voter) | true |
| `SourceIdentity::Settings::trust[Chain]` / `maxEvidenceAgeUs[Chain]` | chain voter trust / evidence age (twice the latched evaluation interval of 5 s) | 1.0 / 10 s |
| latch timers and levels | `chain/ChainLatch.h` `LatchSettings` and `LatchLevels`: see `chain/README.md` "Tuning (not in Config)" | derived |
| `SourceIdentity::Settings::dwellUs` / `minHoldAfterChangeUs` | candidate dwell / hold after a change | 3 s / 10 s |
| `SourceIdentity::Settings::regimeEvaluations` | evaluations a contrary hypothesis must persist after a flagged boundary (it must start at or after the flag, within one dwell) | 3 |
| `SourceIdentity::Settings::MinTimeBetweenChangesUs` (T_min) | derived: max(2 x dwell, minHoldAfterChange) | 10 s |
| `Tracker::Settings::nativeEvidenceReadings` / `nativeEvidenceSeconds` | the veto source: sustained native only (see source_analysis/README.md) | 3 / 1.5 s |

## Environment and diagnostics

| Name | Purpose | Default | Scope (test/debug/runtime) |
|---|---|---|---|
| `VP_SOURCE_ID_EVAL_DIR` | reels folder of SourceIdStreamingEvalTests (then `tools/eval/source_id/replay.py --dir`) | unset (the test skips) | test |
| `VP_SOURCE_ID_EVAL_FFMPEG` / `VP_SOURCE_ID_EVAL_ONLY` | ffmpeg path / reel filter | D:\tools\ffmpeg-full\bin\ffmpeg.exe / all | test |
| `VP_WRITE_PRODUCT_GRAPH_DOC` | regenerates docs/design/product-graph.md in ProductCatalogTests | unset | test |
| history CSV `source-resolution <stamp>[-NNN].csv` | the replay input (`replay.py --srm`, `SrmReplay`) | on when the log folder is set | debug |

## Status and fallbacks

- Ctrl+I / Config line `Source identity: ...` (off, shadow, classical only (<reason>), consensus), plus, with a chain estimator wired and consensus on, ` | chain: H <n>-><N> <kernel or "kernel unsure">; V ...` or ` | classical (chain: <state>[: reasons])`.
- `product.source_geometry` (FallbackCatalog row of the skeleton, `SourceGeometry::Read`): engaged while consensus is on and the geometry record is absent, stale, of another unit version, corrupt, not yet sealed or without a measured interval; the delivered geometry stands in and the reason names the consumer and the cause; recovers by itself.
- Chain re-base held: "chain: n known, kernel unsure (<axis>): re-base held", or "chain: consensus has not adopted the latched <axis> size (classical veto or lag): re-base held".
- Behaviour changes of SID-C2a (VP-own, no Bill file touched): (1) with consensus ON the chain may ADD a re-base (above); (2) with consensus ON the chain is the authority for its latched fields, the classical voters decide only where it abstains; (3) new records, reason code, flag and voter (additive, unit version unchanged). Off and Shadow decisions are unchanged.
- Shadow: log line "source_id would-be: <field> <from> -> <to> (<reason>, support <s>)" per consensus change.
- Consumers fall back to the classical value, visibly (`product.source_quality`), whenever the record is absent, stale, unlatched or another version; in shadow they always use the classical value.
