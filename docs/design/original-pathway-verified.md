# Original pathway overrides: verification

## Baseline: Bill `origin/v2.0.11-beta` (`246353416`, verified 2026-12-02)

All **95 rows** of `src/VP-V/core/OriginalPathway.h` (`OriginalPathway::Overrides()`) were re-verified against pure Bill `origin/v2.0.11-beta` (`246353416`: `MainConfigSchema.h`, `RendererProfileConfig.h`, `UnifiedProfileRuntime.cpp`, `ConfigEditorCore.cpp`, `LibplaceboVideoRenderer.cpp`):

- **94 of 95 rows** are strictly VP-V-only settings (absent from pure Bill `v2.0.11-beta`) and disable VP-V additions without touching any upstream field.
- **1 shared row (`chroma_upscaler`)**: Bill `v2.0.11-beta` retains default `"bicubic"` and the exact same 5 valid filters (`bilinear`, `bicubic`, `lanczos`, `ewa_lanczos`, `ewa_lanczossharp`). `OriginalPathway::IsBillChromaFilter` / `ChromaOverride` preserves any saved Bill filter verbatim and falls back to `"bicubic"` only for unset or VP-only values.
- **Zero conflicts with Bill's 6 new `v2.0.11-beta` keys/ranges:** None of the 6 keys below appear in `OriginalPathway::Overrides()`, and `VpvRendererSettings` (`ReadBase`, `ReadGlobal`, `ReadProfile`, `PostLoad`, `ApplyOriginal`) never reads, mutates, or clobbers any of them on Original:

| Bill `v2.0.11-beta` Key | Section / Group | Accepted Values / Range | Original Pathway Disposition |
|---|---|---|---|
| `auto_raster_diagnostics` | `[logging]` (`MainConfigSchema.h`) | Boolean (`on`/`off`, `true`/`false`, `1`/`0`, `yes`/`no`) | Upstream-owned; untouched by VP-V and never overridden on Original |
| `assume_p3_mastering` | `[vprenderer]` / `display` (`RendererProfileConfig.h`) | Boolean (`on`/`off`, `true`/`false`, `1`/`0`, `yes`/`no`) | Upstream-owned; untouched by VP-V and never overridden on Original |
| `picture_alignment_mode` | `viewport` (`RendererProfileConfig.h`) | Choice: `manual` \| `auto` (`viewport.autoPictureAlignment`) | Upstream-owned; untouched by VP-V and never overridden on Original |
| `subtitle_in_picture_aspect_max` | `viewport` (`RendererProfileConfig.h`, `ConfigEditorCore.cpp`) | `none` or aspect ratio in `1.0..4.0` (e.g. `2.39`, `16:9`) | Upstream-owned; untouched by VP-V and never overridden on Original |
| `ar_oscillation_protection_seconds` | `viewport` / `zoom` (`RendererProfileConfig.h`, `UnifiedProfileRuntime.cpp`) | Number in `0..20` seconds (default `2` s = `2000` ms) | Upstream-owned; untouched by VP-V and never overridden on Original |
| `screen_edge_padding` | `viewport` (`RendererProfileConfig.h`) | Signed integer `-100000..100000` (expanded in `v2.0.11-beta` to allow negative values) | Upstream-owned; untouched by VP-V and never overridden on Original |

Verification unit tests: `src/VP-V/tests/OriginalPathwayV211KeysTests.cpp` (validates positive round-trip parsing, same-path out-of-range negative controls, `OriginalPathway::Overrides()` non-collision, and `VpvRendererSettings::PostLoad` preservation on Original).

---

## Historical Audit Log (`bill-v1.4.02`, 2026-10-24 .. 2026-11-21)

ADR-0019 asked the settings agent to check the `slots.json` `original_pathway.settings` values
marked "verify", and the key names, against the upstream build. The original reference was the
`bill-v1.4.02` worktree (`9ff095fa`, later `a591ad3b`), `src/VideoProcessor-Lib` and `src/VideoProcessor-Config`.

| Slot | slots.json says | Upstream fact | Proposed override |
|---|---|---|---|
| input.capture | `capture_upload: verify` | Upstream has no `capture_upload`; it uploads on the render thread. | `capture_upload: render` |
| input.queue_timing | `target_latency_ms: upstream default (verify)` | Upstream has no `target_latency_ms`; the queue is in frames (`target_frames`, MainConfigSchema / RendererProfileConfig). | remove the key (absent); the queue follows `target_frames` |
| motion.estimation | `motion_engine: off` | `motion_engine` takes only auto / vp / smooth_motion. VP's estimation is switched off by its own keys. | `optical_flow: off`, `motion_ahead_frames: 0` (with `dejudder_strength: 0`, which stops the matcher) |
| motion.consumers | `dejudder_strength: 0 (verify key)` | The key exists and 0 = off. `dither_vectors` takes auto only since D11 (own removed), not off. | `dejudder_strength: 0`, `dejudder_strength_even: 0`, `interpolation: off`, `interpolation_fill_gaps: off`; drop `dither_vectors` (unused once the sigma-delta is off) |
| scaling.output | `downscale_light: upstream default (verify)` | Upstream has no key; libplacebo's default light is linear. | `downscale_light: linear` (the same as absent) |
| output.dither | `sigma_delta: off`, `dithering: upstream default (verify)` | `sigma_delta` is not a key; the key is `temporal_dither`. `dithering` exists upstream with default auto. | `temporal_dither: libplacebo`; `dithering`: leave as configured (an upstream key) |
| drive.* / projector_control | `led_compensation: off` | `led_compensation` is not a key; it is a hook rule name. | `[led_drive.*] enabled: false` (or `command_source: none`) |
| repair.texture_restore | `detail_pulse_stabilise: off`, `texture_restore: off` | correct | as is |
| colour.extended_range | both off | correct (upstream clips) | as is |
| output.calibration_lut | `calibration_lut_stage: libplacebo` | a planned key | as is (planned) |

The other entries name real keys with values the parsers accept, and need no change.

The VP-V Config "Original pathway" switch (`[vpv] pathway: original`) is the Config side. When
the renderer reads it, the overrides above are applied in the renderer, never written over the
user's values in the file.

Bill v1.4.02 merge (2026-10-31): rows added after re-checking against Bill `a591ad3b` (settings bug hunt 32 items 1, 2, 4): `deband_grain: on` (Bill keeps libplacebo's deband grain), `chroma_upscaler: bicubic` (Bill's default), `source_range: auto` and `upscale_light: linear` (VP-only overrides neutral).

`source_geometry_detect` (SK-ORIGINAL, GEM-173, 2026-11-21): absent in `bill-v1.4.02` (`9ff095fab`) and `origin/v2.0.11-beta` (`246353416`); `all` = the built-in default, recognises nothing with `source_resolution native`, engages no line (entering the Original pathway releases a line engaged in VP-V).
