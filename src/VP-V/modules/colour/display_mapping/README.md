# DV display mapping (draft owner module, `colour.display_mapping`)

Unit **colour** | order 200 | status **draft**

Draft owner of the DV display-mapping split (successor of `colour.sdr_tone_shape`'s DV parts). Its three pipeline stages are the built slots `colour.dm_pre` (order 85, Host), `colour.dm_curve` (172, Libplacebo colour map) and `colour.dm_trims` (205, PreOutput), all `Status::Built` (`core/PipelineSlots.h:106-108`); CAM16 stays slot `colour.appearance`. (Updated 2026-12-05: the three slots were placeholders when this module was drafted; they are built and carry the DV display-mapping passes. The per-slot READMEs `dm_pre`, `dm_curve` and `dm_trims` hold the detail.)

## Design goal, philosophy and decisions

Sources: handover refs/125-dv-display-mapping-proposal.md (design, parts marked STALE superseded by the brief) and lead8/brief-DVDM.md; written by lane DVDM 2026-11-14.

- P1 is behaviour-free: the Dolby-style curve and trim headers (DvDolbyStyle, DvTrimSelection, DolbyVisionTrims, DvHostStage) and AmbientAdaptation move here under the two-commit pure-move rule (forwarding headers are kept at the old paths so Bill-owned files keep 0 changed lines).
- Slot ids are appended, never inserted; the three dm slots were appended as placeholders (no pass, no hook, zero cost) in P1 and have since been built (`Status::Built`; Updated 2026-12-05).
- DV gating stays on `colour.sdr_tone_shape` in P1; re-gating DV onto the dm slots changes behaviour and is a later phase.
- The faithful (Dolby) trim order is the P7 target. It is NOT built at 2026-12-05: trims are still a VP pass after libplacebo's tone map, the Dolby-order pieces exist only as the off-by-default switches `dv_trims_tone_chroma` and `dv_trims_ictcp_hue` (`DvFidelity.cpp`), and the prebuilt next-scene gamut LUT with a double-buffered swap at the cut does not exist; the owner decision (OD 2026-11-12 17:01) is tracked by a 102b row with a trigger. Original pathway stays Bill byte for byte.

## CF-1 P2: DvMath fold and the dv_metadata decision

- `DvMath.h` is the one implementation of the ST 2084 PQ transfer and of the BT.2100 ICtCp matrices (with Mul/Invert). `DolbyVisionTrims::PqFromNits/NitsFromPq` and `DvDolbyStyle::kRgb2020ToLms/kLmsToIctcp/Mul/Invert` forward to it with identical arithmetic (bit for bit, `DvMathTests`). At this tip the colour unit held a single PQ implementation and a single ICtCp matrix set (DvTrimSelection and DvDolbyStyle already called DolbyVisionTrims); the fold moves them to a neutral home so the trims, selection and curve share one. PQ copies outside colour (LedRawTransfer.cpp, LightLevelLut.h, RegionEvidence, AdaptiveDownscale, HdrVerify, PatternCodes) are not touched here; reported to the lead.
- `product.dv_metadata` is NOT activated: the metadata record (`convertedPayload->dolby` / DvMetadataHold) is produced by input.signal and read in the VP-V modules only by this module (DvHostStage) plus the diagnostics/compare capture inside input.signal itself, so the "at least two reader modules" condition does not hold. It stays internal. Revisit when a second module (for example CAM16 / L11 handling) reads it.
- Room-light parts of the original P2 are out of scope (DV2-ROOM-LIGHT).
