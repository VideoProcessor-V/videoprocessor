# quality_pattern (contract only; no code yet)

Standalone source-analysis unit. Labels each UNIQUE source frame with its role in the encoder's quality pattern, from
decoded pixels only. Exposed only through the skeleton products `quality_pattern` (lead 2, final) and
`quality_pattern.causal` (provisional); input product `coding_evidence`. Consumers (temporal detail, source identity,
dither need, deband) read the product; they never reach into this unit. Offline prototype and numbers: branch
`td/s0-anchors`, `tools/eval/td2/anchors_v2.py`, `D:\codex\td2-study\anchors\SUMMARY-anchors*.md`. Status: the prototype
does not yet meet the S-13 targets; this contract is the interface the port will honour.

## Product record (one per unique source frame, ~64 B, history 128)
| field | meaning |
|---|---|
| frame_stamp | stamp of the unique source frame (cadence repeats never get a record) |
| role | `I`, `P` (P-like anchor, includes pyramid ref-B at low QP), `b` (non-anchor), `abstain`, `HALT` |
| p_anchor, p_I | calibrated probabilities (0..1) |
| confidence | `confident` (p_anchor >= 0.8 or <= 0.2) / `weak` |
| final | true for `quality_pattern` once frame N+2 evidence exists; always false for `.causal` |
| lock_state | `unlocked`, `candidate`, `locked`, `holding` (see below) |
| lock_period_I, lock_period_P, lock_phase | frames, derived from measured evidence, never hard-coded |
| reason | code: `cut_I`, `pattern_predicted`, `pixel_confirmed`, `pixel_override`, `weak_evidence`, `overlay_excluded`, `overlay_halt`, `lock_reset_*`, `short_lead` |
| geometry_used | whether source-identity geometry (native size, kernel, sharpening) was applied |
Memory feedback (refresh, ST build, checkpoint, anchor pass) keys only on `final` roles. Provisional roles may set tolerances.

## Inputs
- `coding_evidence` (P16): grid-based and copy features. Grid features need the OPTIONAL source-identity geometry (native
  geometry, resampling kernel, sharpening estimate); without it the unit uses grid-free evidence only (cadence lock, neighbour
  blend residual, skip/copy signature).
- Cadence indicator: repeats are dropped before the unit (unique frames only).

## Lock behaviour (target design)
Candidate period/phase of I and P anchors from the quality signal; positions predicted and confirmed per frame; lock held while
confirmations agree. Reset on resync, format change, scene-cut irregularity, sustained disagreement, stream start/stop (menu to stream
without an HDMI re-send). Overlay pixels are excluded from features; if exclusion is impossible the role is `HALT` (visible) and
the lock re-forms. Never a silent fallback: state shown in Ctrl+I, Config status, one-time notice, Ctrl+Alt+D.

## Settings (doc 70 template; defaults provisional)
| key | section | type | range | default | Config placement | Original | fallbacks/status | tiers |
|---|---|---|---|---|---|---|---|---|
| quality_pattern | Temporal detail > Source analysis | bool | on/off | on | Config > Source analysis | n/a (new) | off -> consumers use L3 plain carry, visible | all |
| quality_pattern_lead | same | int frames | 0..2 | 2 | advanced | n/a | < 2 effective lead -> `.causal`, visible | budget-driven |
| quality_pattern_threshold | same | float | 0.4..0.9 | 0.6 | advanced | n/a | none | all |
| quality_pattern_lock | same | bool | on/off | on | advanced | n/a | off -> per-frame decision only | all |
| quality_pattern_abstain_band | same | float | 0..0.3 | 0.2 | advanced | n/a | widen -> more abstain | all |

## Mapping to the reserved product format (doc 72 items 2 and 3; checked 2026-11-07)
`core/Products.h` / `ProductCatalog.h` at this base do not yet contain `quality_pattern`, `quality_pattern.causal` or `coding_evidence`
(the lead appends the reservations at integration, doc 72 step 3), so there is no token mismatch to fix; this unit declares no ids.
Graph edges per doc 72: `quality_pattern` reads `coding_evidence` lag 0, lead 1, lead 2 and itself at lag 1; `quality_pattern.causal`
reads `coding_evidence` lag 0 and itself at lag 1 (never `quality_pattern`). Field mapping to the ~64 B record: role I -> anchor-I,
P -> anchor-P, b -> B-level, abstain -> unknown, repeat -> never recorded (Indicator skips it). Two additions the lead must accept or
refuse: (a) `HALT` is carried as role unknown + reason bit `overlay_halt` + `halt` flag (no new role value); (b) the lock fields
(`lock_state`, `lock_period_I/P`, `lock_phase`) extend "GOP-period estimate" and "mini-GOP depth" and need 3 bytes. Reason bits (u16):
cut_I, pattern_predicted, pixel_confirmed, pixel_override, weak_evidence, overlay_excluded, overlay_halt, lock_acquired,
lock_reset_cut, lock_reset_overlay, lock_reset_misses, lock_reset_disagreement, short_lead.
