# DV display mapping: curve (`colour.dm_curve`)

Unit: **colour** | side: processing | order: 172 | status: **built** | hook point: LIBPLACEBO

## Purpose / why

The tone curve inside libplacebo's colour map for Dolby Vision pictures (CF-1 P3: own switch, independent of sdr_tone_shape; `dv_tone_mapping` = libplacebo | dolby_style, an approximation, never labelled Dolby Vision). `dv_display_mapping` = vp | original is the either/or master for both DV slots: original is Bill's libplacebo mapping, no VP curve or trims.

## Design goal, philosophy and decisions

Reserved by lane DVDM P1 (2026-11-14) from the VP-V DV display-mapping proposal (handover refs/125-dv-display-mapping-proposal.md) and the DVDM brief (lead8/brief-DVDM.md). The slot id is appended, never inserted, because L-CORE's StageAfter keys use uint8(slot id); its pipeline position is the `order` field. Placeholder: no pass, no hook, zero cost.

## Settings table

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| `dv_display_mapping` | profile ([vprenderer.Default] and matching profiles) | enum | vp, original | vp | VP-V > Colour > Main > Display mapping | Original pathway sets `original` (ADR-0019) | DV display mapping: container; calibration LUT: display mapping | - |
| `hdr10_plus` | profile ([vprenderer.Default] and matching profiles) | enum | off, auto | off | VP-V > Colour > Main > Display mapping | Original pathway sets `off` (ADR-0019) | HDR10+ (SMPTE ST 2094-40) dynamic per-scene display mapping (`auto`) with fast-attack/slow-release measured-peak DTM fallback on static HDR10 scenes when peak detection is on; `off` leaves static HDR10 mapping unchanged | not tiered |
| `dv_l1_authority` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Colour > Advanced > Dolby Vision metadata (under test) | Original pathway sets `off` (ADR-0019) | Under test (owner rule 115 COLOUR 23: off until judged against LLDV). L1 scene max/avg (+ L3 with dv_l3_scene_min) written into the picture's scene values and libplacebo's peak detection removed while L1 is valid (beta: dynamic_target off, film_strength kept as configured under dolby_style). Status: the DV ingress line lists the switches on ("DV metadata (under test): ..."); held while the temporal renderer (smooth motion / deinterlace) runs: \"DV metadata switches\" under Fallbacks engaged.  | not tiered |
| `dv_l1_cie_y` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Colour > Advanced > Dolby Vision metadata (under test) | Original pathway sets `off` (ADR-0019) | Under test (owner rule 115 COLOUR 23: off until judged against LLDV). libplacebo's colour map reads the CIE_Y (L1) metadata only (the configured hdr metadata type is restored when off). Status: the DV ingress line lists the switches on ("DV metadata (under test): ..."); held while the temporal renderer (smooth motion / deinterlace) runs: \"DV metadata switches\" under Fallbacks engaged.  | not tiered |
| `dv_l3_scene_min` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Colour > Advanced > Dolby Vision metadata (under test) | Original pathway sets `off` (ADR-0019) | Under test (owner rule 115 COLOUR 23: off until judged against LLDV). L3 offsets added to L1, and the bounded per-scene black (0.05-nit floor) for the Dolby-style curve's min_luma. Status: the DV ingress line lists the switches on ("DV metadata (under test): ..."); held while the temporal renderer (smooth motion / deinterlace) runs: \"DV metadata switches\" under Fallbacks engaged.  | not tiered |
| `dv_l9_primaries` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Colour > Advanced > Dolby Vision metadata (under test) | Original pathway sets `off` (ADR-0019) | Under test (owner rule 115 COLOUR 23: off until judged against LLDV). L9 mastering primaries (dovi_tool primaries.rs table, or the 16-byte custom set) written into hdr.prim; an index without usable primaries is shown, never applied. Status: the DV ingress line lists the switches on ("DV metadata (under test): ..."); held while the temporal renderer (smooth motion / deinterlace) runs: \"DV metadata switches\" under Fallbacks engaged.  | not tiered |
| `dv_scene_refresh_reset` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Colour > Advanced > Dolby Vision metadata (under test) | Original pathway sets `off` (ADR-0019) | Under test (owner rule 115 COLOUR 23: off until judged against LLDV). scene_refresh_flag on a fresh picture resets libplacebo's peak state (only while peak detection runs) and marks a CAM16 cut; at most once per 0.5 s, suppressed ones counted. Status: the DV ingress line lists the switches on ("DV metadata (under test): ..."); held while the temporal renderer (smooth motion / deinterlace) runs: \"DV metadata switches\" under Fallbacks engaged.  | not tiered |
| `dv_l5_bounds` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Colour > Advanced > Dolby Vision metadata (under test) | Original pathway sets `off` (ADR-0019) | Under test (owner rule 115 COLOUR 23: off until judged against LLDV). L5 active area seeds the LED APL rectangle and the peak-detect crop only until the optical trusted bounds settle (cold start). Status: the DV ingress line lists the switches on ("DV metadata (under test): ...");  | not tiered |
| `dv_ms_weight` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Colour > Advanced > Dolby Vision metadata (under test) | Original pathway sets `off` (ADR-0019) | Under test (owner rule 115 COLOUR 23: off until judged against LLDV). the trim's ms_weight may LOWER the P14 contrast recovery (x ms/2048, capped at 1.0); never turns it on or raises it. Status: the DV ingress line lists the switches on ("DV metadata (under test): ...");  | not tiered |
| `dv_resync_relatch` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Colour > Advanced > Dolby Vision metadata (under test) | Original pathway sets `off` (ADR-0019) | Under test (owner rule 115 COLOUR 23: off until judged against LLDV). a resync FULL resets VP's DV state, and the DV tunnel session at a new queue generation (else 'relatch not wired', the base). Status: the DV ingress line lists the switches on ("DV metadata (under test): ...");  | not tiered |

- R2-FIX-DVFID: the fourteen DV metadata fidelity switches (dv_l1_authority ... dv_resync_relatch) are documented in their slots' READMEs (dm_curve here, dm_trims, appearance); each is its own key, default off.

<!-- vpv-settings-tests:begin (generated by tools/vpv_tests/seed_module_readmes.py) -->

## Settings

- Keys: `dv_display_mapping`, `dv_tone_mapping`, `dv_l1_authority`, `dv_l1_cie_y`, `dv_l3_scene_min`, `dv_l9_primaries`, `dv_scene_refresh_reset`, `dv_l5_bounds`, `dv_ms_weight`, `dv_resync_relatch`.
- Tiers: all tiers (libplacebo tone function).
- VP-V page, Colour tab: individual settings with GPU cost marks (+/++/+++; no tier slider).
- VP-V toggles on this tab: `dv_display_mapping`, `dv_l1_authority`, `dv_l1_cie_y`, `dv_l3_scene_min`, `dv_l9_primaries`, `dv_scene_refresh_reset`, `dv_l5_bounds`, `dv_ms_weight`, `dv_resync_relatch`, `hdr10_plus`.
- Plain-language guide: [docs/settings/VP-settings-reference.md#6-colour](../../../../../docs/settings/VP-settings-reference.md#6-colour).
- Fallback entry ("Fallbacks engaged"): `DV display mapping (curve): off (<reason>)`.

## Tests

- Placeholder (byte-identity on/off, zero cost): byte-identical with the slot off; zero hooks when off.
- Isolation (fixed inputs, expected outputs, cost): MISSING.
- Contract (formats, geometry, fallback entry): slot off: no pass and no hook, pipeline byte-identical.
- Chain (total delay at the 4/3/2-frame budgets): MISSING.
- Combinations: pairwise / high-risk / random lines in `tests/vpv/` that set this slot's unit (`tools/run_combinations.ps1`); matrix: `docs/design/slot-test-matrix.md`.

<!-- vpv-settings-tests:end -->

## Contrast recovery and tone LUT size (CF-1 P4)

`display_mapping/DmCurve.h`: for Dolby-style DV pictures the contrast recovery given to libplacebo follows the P14 need (`SourceQualityView`, never a private estimate; absent reading shows the existing "contrast recovery: classical quality" line), and the tone LUT size is the smallest of a ladder whose linear interpolation stays under 0.25 12-bit codes of the analytic curve over every I code of the scene range (measured, cached per scene). No new key; Original pathway leaves both at libplacebo's values.
