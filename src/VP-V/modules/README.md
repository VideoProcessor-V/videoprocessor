# VP-V modules

One folder per pipeline slot (`<unit>/<slot>/`). Each folder holds:

- `README.md`: the module doc;
- `MANIFEST.json`: required/optional components, config keys, upstream modules, the fallback,
  and the LIVE FILE LIST;
- `tests/`;
- the slot's code, once it has migrated.

The tree mirrors `docs/design/slots.json`. The master component list is
`docs/design/components-master.json`, generated from the manifests.

- **Drift check:** `python tools/check_module_manifests.py` exits 1 on any mismatch.
  Regenerate the master list with `--write`. `python tools/check_readme_vs_code.py --strict` checks
  every module `MANIFEST.json` against its `README.md` header and `live_files` on disk.
- **No duplicate source.** Most module code now lives directly under `src/VP-V/modules/<unit>/<slot>/`
  (`migrated` or `partly migrated` in each `MANIFEST.json`) and is compiled via
  `src/VP-V/build/VpvRendererCommon.items.props` (shared by both renderer projects). Only
  `colour/tone_gamut`, `scaling/geometry`, and `control/config` (schema/legacy config host files)
  still have `code_location: legacy` entries; moved files leave no copy behind.
- **Order and moves:** see `src/VP-V/core/README.md`. A module moves only within its zone
  (ADR-0021).

### Pipeline slots (`docs/design/slots.json`)

| Order | Slot | Side | Zone | Status | Folder |
|---|---|---|---|---|---|
| 10 | Capture (`input.capture`) | input | host | built | [input/capture](input/capture/README.md) |
| 20 | Signal (`input.signal`) | input | host | built | [input/signal](input/signal/README.md) |
| 30 | Queue + timing (`input.queue_timing`) | input | host | built | [input/queue_timing](input/queue_timing/README.md) |
| 40 | Source analysis (`input.source_analysis`) | input | host | partial | [input/source_analysis](input/source_analysis/README.md) |
| 50 | Motion estimation + vector store (`motion.estimation`) | input | front_end | built | [motion/estimation](motion/estimation/README.md) |
| 60 | Re-base (entrance stage 2a) (`scaling.rebase`) | input | front_end | built | [scaling/rebase](scaling/rebase/README.md) |
| 70 | Encoding repair (entrance stage 1) (`repair.encoding`) | input | front_end | placeholder | [repair/encoding](repair/encoding/README.md) |
| 80 | Deband (`repair.deband`) | input | front_end | built | [repair/deband](repair/deband/README.md) |
| 85 | DV pre-deband (`colour.dm_pre`) | input | host | built | [colour/dm_pre](colour/dm_pre/README.md) |
| 90 | Texture restore + breathing add-on (`repair.texture_restore`) | input | front_end | built | [repair/texture_restore](repair/texture_restore/README.md) |
| 100 | 4K route (entrance stage 2b) (`scaling.route_4k`) | input | front_end | built | [scaling/route_4k](scaling/route_4k/README.md) |
| 110 | Refine net (`scaling.refine`) | input | front_end | placeholder | [scaling/refine](scaling/refine/README.md) |
| 120 | Chroma upscale (`scaling.chroma_upscale`) | input | front_end | placeholder | [scaling/chroma_upscale](scaling/chroma_upscale/README.md) |
| 125 | Scaling shared helpers (`scaling.shared`) | input | host | placeholder | [scaling/shared](scaling/shared/README.md) |
| 130 | Vector delivery (`motion.vector_delivery`) | processing | host | partial | [motion/vector_delivery](motion/vector_delivery/README.md) |
| 140 | Motion consumers (`motion.consumers`) | processing | front_end | built | [motion/consumers](motion/consumers/README.md) |
| 150 | Geometry (`scaling.geometry`) | processing | libplacebo | built | [scaling/geometry](scaling/geometry/README.md) |
| 160 | Output scaling (hybrid SSIM + D) (`scaling.output`) | processing | libplacebo | partial | [scaling/output](scaling/output/README.md) |
| 170 | Tone + gamut map (`colour.tone_gamut`) | processing | libplacebo | built | [colour/tone_gamut](colour/tone_gamut/README.md) |
| 172 | DV display-mapping curve (`colour.dm_curve`) | processing | libplacebo | built | [colour/dm_curve](colour/dm_curve/README.md) |
| 175 | BTB/WTW preservation (`colour.extended_range`) | processing | libplacebo | built | [colour/extended_range](colour/extended_range/README.md) |
| 200 | SDR tone shape + DV trims (`colour.sdr_tone_shape`) | output | output_hooks | built | [colour/sdr_tone_shape](colour/sdr_tone_shape/README.md) |
| 205 | DV trims (`colour.dm_trims`) | output | output_hooks | built | [colour/dm_trims](colour/dm_trims/README.md) |
| 210 | Stage 13 appearance (CAM16) (`colour.appearance`) | output | output_hooks | built | [colour/appearance](colour/appearance/README.md) |
| 220 | LED measurement (`drive.led_measure`) | output | output_hooks | built | [drive/led_measure](drive/led_measure/README.md) |
| 230 | LED compensation (adaptive gamma) (`drive.led_compensation`) | output | output_hooks | built | [drive/led_compensation](drive/led_compensation/README.md) |
| 240 | Black level correction (`drive.black_level`) | output | output_hooks | placeholder | [drive/black_level](drive/black_level/README.md) |
| 250 | Projector calibration LUT (`output.calibration_lut`) | output | output_hooks | partial | [output/calibration_lut](output/calibration_lut/README.md) |
| 260 | Dither / sigma-delta (`output.dither`) | output | quantise | built | [output/dither](output/dither/README.md) |
| 270 | Presentation (`output.presentation`) | output | present | built | [output/presentation](output/presentation/README.md) |
| 900 | Projector control (`drive.projector_control`) | control | host | built | [drive/projector_control](drive/projector_control/README.md) |
| 910 | Net runtime + fingerprints (`control.net_runtime`) | control | host | placeholder | [control/net_runtime](control/net_runtime/README.md) |
| 920 | Status, fallbacks + diagnostics (`control.diagnostics`) | control | host | partial | [control/diagnostics](control/diagnostics/README.md) |
| 930 | Config + tiers (`control.config`) | control | host | partial | [control/config](control/config/README.md) |

### Draft / owner modules (not in `slots.json`, tracked via `MANIFEST.json`)

| Order | Module | Unit | Status | Folder |
|---|---|---|---|---|
| 85 | Shared grain split (`repair.grain_split`) | repair | draft | [repair/grain_split](repair/grain_split/README.md) |
| 90* | Temporal detail (`repair.temporal_detail`) (*MANIFEST label only: no slot in `PipelineSlots.h` yet, and 90 is the order of `repair.texture_restore`; TD's real order is assigned when it connects) | repair | draft | [repair/temporal_detail](repair/temporal_detail/README.md) |
| 200 | Display mapping owner (`colour.display_mapping`) | colour | draft | [colour/display_mapping](colour/display_mapping/README.md) |
| 940 | Skeleton activation + GPU memory (`control.skeleton`) | control | draft | [control/skeleton](control/skeleton/README.md) |
| 945 | Renderer host seam (`control.renderer`) | control | draft | [control/renderer](control/renderer/README.md) |
