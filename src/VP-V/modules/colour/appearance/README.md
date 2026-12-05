# Stage 13 appearance (CAM16) (`colour.appearance`)

Unit: **colour** | side: output | order: 210 | status: **built** | hook point: PRE_OUTPUT

## Purpose / why

CAM16 Stevens/Hunt appearance matching from reference to dim-screen conditions (static per viewing setup), replacing the manual gamma boost + saturation. Off by default; on after the i1Pro screen-white measurement.

## Contract

- Input: linear target RGB at output size
- Output: same domain; BTB/WTW codes pass through unchanged
- Geometry: output size
- Delay share: 0 frames; a few dozen ALU ops per pixel
- Look-ahead: none

Note (owner 2026-11-12, CF-C AMBIENT): `ambient_adapt` and `ambient_adapt_strength` are retired (accepted, they do nothing; a saved `ambient_adapt = on` raises one visible notice and Config rewrites it to `off`). The one room light sensor filter feeds this stage and the LED shadow cap (`intent_black = led_protect`); the render target black is always `sdr_black_nits`.

### 3D LUT cache & 177-probe re-bake contract (`Cam16LutCache`)

- `Cam16LutCache::Cache` bakes a 33^3 FP32 (`rgba32f`) tetrahedral 3D LUT for the baked uniforms (`KeyFromParameters` ignores the four per-pixel uniforms `apx_strength`, `apx_veil`, `apx_screen_nits`, and `apx_knee`).
- When a room-slewed baked parameter changes between frames (no cut, valid `outputBits`), `Decide` / `DecideCached` compares `next` against the `baked` key directly in double precision across a fixed **177-point probe lattice** (`BakedProbes::kCount = 177`):
  - **125** coarse `5^3` lattice nodes (`{0, 0.25, 0.5, 0.75, 1}^3`: all 8 corners, face centres, edge midpoints, interior quarters),
  - **28** non-quarter neutral-axis nodes (`i/32` for `i = 0..32, i % 8 != 0`, completing all 33 diagonal nodes of the 33^3 LUT),
  - **24** odd-eighth primary and secondary edge points (`e/8` for `e in {1, 3, 5, 7}` along the 6 RGB/YMC edges, where CAM16 surround and gamut bisection act most).
- The LUT is kept while the worst channel deviation across all 177 probes stays within `KeepBound(outputBits) = 1 / (4 * 2^outputBits)` (1/4 output code) against the baked key (so slew error never accumulates). Cuts, non-slewed setting changes, unknown `outputBits`, or device epoch changes always re-bake immediately.
- `Cache` stores the baked key's 177 probe outputs in `BakedProbes` (invalidated on every new bake, failure, or `Release()`) so `DecideCached` runs `EvalCore` only for `next` on kept slewed frames, halving per-frame render-thread CPU cost with bit-identical decisions.

## Settings

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| `dv_l11_whitepoint` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Colour > Advanced > Dolby Vision metadata (under test) | Original pathway sets `off` (ADR-0019) | Under test (owner rule 115 COLOUR 23: off until judged against LLDV). CAM16's reference white from the L11 whitepoint code (6504 + 375 x code K; not in public dovi_tool beyond the range check). Status: the DV ingress line lists the switches on ("DV metadata (under test): ..."); | not tiered |
| `mode` | [ambient] | enum | off, manual, sensor | off | Config > VP-V page > On both pathways > Room lights > Room lights | n/a (VP-only) | off: rules see no room state; manual: the room set by room; sensor: a serial light sensor decides, falling back to room without readings. | not tiered |
| `room` | [ambient] | enum | dark, lit | dark | Config > VP-V page > On both pathways > Room lights > Room | n/a (VP-only); feeds the profile rules' ambient variable, not a renderer setting | The room in manual mode and the fallback when the sensor is not reporting. | not tiered |
| `lux_lit` | [ambient] | float | 0 to 100000 | 20 | Config > VP-V page > On both pathways > Room lights > Lit above (lux) | n/a (VP-only); feeds the profile rules' ambient variable, not a renderer setting | Sensor mode: above this the room is lit. | not tiered |
| `lux_dark` | [ambient] | float | 0 to 100000 | 8 | Config > VP-V page > On both pathways > Room lights > Dark below (lux) | n/a (VP-only); feeds the profile rules' ambient variable, not a renderer setting | Sensor mode: below this the room is dark, in between it stays as it was; clamped so it never exceeds lux_lit. | not tiered |
| `hold_s` | [ambient] | float | 0 to 600 | 5 | Config > VP-V page > On both pathways > Room lights > Hold (seconds) | n/a (VP-only); feeds the profile rules' ambient variable, not a renderer setting | Sensor mode: a new room state must last this many seconds before it is taken. | not tiered |
| `port` | [ambient] | string | COM1 to COM256 (sensor mode) | empty | Config > VP-V page > On both pathways > Room lights > Sensor port | n/a (VP-only); feeds the profile rules' ambient variable, not a renderer setting | The light sensor's own serial port; refused when equal to the projector's port. | not tiered |
| `baud` | [ambient] | int | 1200 to 921600 | 115200 | Config > VP-V page > On both pathways > Room lights > Sensor speed (baud) | n/a (VP-only); feeds the profile rules' ambient variable, not a renderer setting | Serial speed of the light sensor. | not tiered |
| `appearance` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Colour > Main > Room and appearance (experimental) | Original pathway sets `off` (ADR-0019) | CAM16 room and screen adaptation; replaces the gamma boost and saturation steps and takes over from `ambient_adapt` while on. OFF is shown on the Config card; a lost shader, a lost room sensor, L11 reference mode and the `ambient_adapt` exclusion are listed under Fallbacks engaged | same on all (not tiered) |
| `appearance_room` | profile ([vprenderer.Default] and matching profiles) | enum | cinema, living_low, living_lit, auto | cinema | VP-V > Colour > Main > Room and appearance (experimental) | Original pathway sets `cinema` (ADR-0019) | The room the picture is adapted to; auto follows the room light sensor (no reading: dark assumed, listed under Fallbacks engaged) | same on all (not tiered) |
| `appearance_strength` | profile ([vprenderer.Default] and matching profiles) | float | 0.0 - 1.0 | 1 | VP-V > Colour > Main > Room and appearance (experimental) | n/a (VP-only): unchanged by the Original pathway | How much of the adaptation is applied (0 leaves the picture unchanged) | same on all (not tiered) |
| `appearance_screen_white_nits` | profile ([vprenderer.Default] and matching profiles) | float | 1 - 1000 | 48 | VP-V > Colour > Main > Room and appearance (experimental) | n/a (VP-only): unchanged by the Original pathway | The screen white the picture is adapted to, used as given until the measured switch is on | same on all (not tiered) |
| `appearance_screen_white_measured` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Colour > Advanced > Room and appearance: tuning | n/a (VP-only): unchanged by the Original pathway | Says the screen white above was measured; while off the Config card says it is not measured | same on all (not tiered) |
| `appearance_honour_l11` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | on | VP-V > Colour > Advanced > Room and appearance: tuning | n/a (VP-only): unchanged by the Original pathway | A picture that carries the L11 reference-mode flag keeps reference viewing conditions: the room is ignored (listed under Fallbacks engaged) | same on all (not tiered) |
| `ambient_max_black_nits` | profile ([vprenderer.Default] and matching profiles) | float | 0.0 - 10.0 | 1 | VP-V > Colour > Advanced > Room light: values | n/a (VP-only): unchanged by the Original pathway | The black level (nits) the adaptation never exceeds | same on all (not tiered) |
| `ambient_screen_reflect` | profile ([vprenderer.Default] and matching profiles) | float | 0.0 - 1.0 | 0.01 | VP-V > Colour > Advanced > Room light: values | n/a (VP-only): unchanged by the Original pathway | Light the screen reflects back, cd/m2 per lux of room light; effective black = display black + strength x lux x this | same on all (not tiered) |
| `ambient_tau_down_s` | profile ([vprenderer.Default] and matching profiles) | float | 1.0 - 1800.0 | 90 | VP-V > Colour > Advanced > Room light: values | n/a (VP-only): unchanged by the Original pathway | Seconds the target takes to follow a falling room light | same on all (not tiered) |
| `ambient_tau_up_s` | profile ([vprenderer.Default] and matching profiles) | float | 1.0 - 600.0 | 15 | VP-V > Colour > Advanced > Room light: values | n/a (VP-only): unchanged by the Original pathway | Seconds the target takes to follow a rising room light | same on all (not tiered) |


- Existing keys: (none)
- Keys: `appearance`, `appearance_strength`, `appearance_room`, `appearance_screen_white_nits`, `appearance_screen_white_measured`, `appearance_honour_l11`
- Tiers: every tier when on (cost ~0)

## Fallbacks

- "Fallbacks engaged" entry: Appearance: off (shader failed)
- Behaviour: Failure -> off, previous gamma boost/saturation restored.

## Net fingerprint / upstream

- Fingerprint: (none)
- Upstream modules: `colour.sdr_tone_shape`

## How to build / test

Build the solution via the shared build-slot runner (see AGENTS.md); tests single-threaded; GPU tests only on mains with `VP_TEST_ADAPTER=NVIDIA`.

Placeholder tests:
- byte-identical with the slot off
- zero hooks when off

Isolation tests:
- identity at equal conditions; reference CAM16 grey ramp / primaries / skin; monotonic J; hue within 1 degree

Contract tests:
- BTB/WTW probe codes identical on and off

Chain tests:
- constant output across synthetic LED dimming with compensation on

## Known issues / open items

- one owner per correction with the ambient light sensor (no double correction)

## Where the code lives (live file list)

Code location: **module (room light sensor config/logic; slot placeholder)**. The authoritative list is `live_files` in [MANIFEST.json](MANIFEST.json).

- `src/VP-V/modules/colour/appearance/AmbientConfig.h` (M2 item 11: the [ambient] room light sensor configuration keys, moved from `src/VideoProcessor-Lib/`)

Note: `AmbientAdaptation.h` lives in `src/VP-V/modules/colour/display_mapping/` (its legacy forwarding header here was retired in Wave P1a).

## Migration directive

Code moves into this folder only when this slot is touched (opportunistic until M1, a dedicated phase after M1, finished by M2). A move = `git mv` + project/include updates + this module's `live_files` + `docs/design/components-master.json` (regenerate with `python tools/check_module_manifests.py --write`) in the SAME commit, with the build, this module's tests and the chain-gate subset passing. Never leave a copy behind; one module per change; never during a release/deploy window. Update this README in the same commit as any slot change.

## Links

- Design: [VP-pipeline-final.md](../../../../../docs/design/VP-pipeline-final.md)
- Slot data: [slots.json](../../../../../docs/design/slots.json)
- Decisions: ADR-0014 in [docs/decisions](../../../../../docs/decisions/README.md)

<!-- vpv-settings-tests:begin (generated by tools/vpv_tests/seed_module_readmes.py) -->

## Settings

- Keys: `appearance`, `appearance_honour_l11`, `appearance_room`, `appearance_screen_white_measured`, `appearance_screen_white_nits`, `appearance_strength`, `dv_l11_whitepoint`.
- Tiers: every tier when on (cost ~0).
- VP-V page, Colour tab: not tiered (libplacebo does the colour in every tier; the cheaper combined HDR->SDR LUT for Classic/Low is not yet implemented.).
- Listed under the tier: `dv_l11_whitepoint`, `appearance`, `appearance_room`, `appearance_screen_white_measured`, `appearance_honour_l11`.
- Plain-language guide: [docs/settings/VP-settings-reference.md#6-colour](../../../../../docs/settings/VP-settings-reference.md#6-colour).
- Fallback entry ("Fallbacks engaged"): `Colour appearance (shader missing: shaders\vp_cam16_appearance.glsl did not load)`.

## Tests

- Placeholder (byte-identity on/off, zero cost): byte-identical with the slot off; zero hooks when off.
- Isolation (fixed inputs, expected outputs, cost): identity at equal conditions; reference CAM16 grey ramp / primaries / skin; monotonic J; hue within 1 degree.
- Contract (formats, geometry, fallback entry): BTB/WTW probe codes identical on and off.
- Chain (total delay at the 4/3/2-frame budgets): constant output across synthetic LED dimming with compensation on.
- Combinations: pairwise / high-risk / random lines in `tests/vpv/` that set this slot's unit (`tools/run_combinations.ps1`); matrix: `docs/design/slot-test-matrix.md`.

<!-- vpv-settings-tests:end -->
