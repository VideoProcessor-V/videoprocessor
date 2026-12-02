# dv_trims against a certified reference (hardware step, planned)

Goal: calibrate VP's non-certified `dv_trims` (L2 trims applied after libplacebo's tone
mapping) against Dolby's certified engine in the Apple TV. Same authored file, two routes:

1. **Reference:** Apple TV plays the file in **LLDV** mode (player-led: the Apple TV's
   certified Dolby engine applies the mapping and the trims for the EDID's target) ->
   capture card -> VP raw recording (`VP_RAW_CAPTURE_PATH`, Ctrl+Alt+W).
2. **VP:** the same file in **TV-led tunnel** mode -> VP with `dv_trims: off`, then `on`
   (Ctrl+Alt+S captures, or the raw recording rendered with
   `DvAutotestGpuRendersTunnelCorpusForLldvCompare`).

Compare patch by patch with the manifest (below) and `tools/dv_compare/dv_lldv_vs_tunnel.py`.

## The test file

`tools/dv_synth/export_hevc.py` (software only: libx265 through ffmpeg, dovi_tool 2.3.4
`generate` + `inject-rpu`; no hardware encoders):

```
python -I tools\dv_synth\export_hevc.py D:\codex\dv-synth-hevc --ffmpeg D:\tools\ffmpeg-full\bin\ffmpeg.exe --dovi-tool D:\tools\dovi_tool\dovi_tool.exe
```

- `dv-synth-p81.hevc`: Dolby Vision **profile 8.1** (HDR10-compatible BT.2020 PQ 4:2:0
  10-bit base layer + one RPU per frame), 1920x1080 23.976, 3 scenes x 48 frames: the
  corpus's policy pictures (wedge, colour patches, ramps, extremes) mastered at 4000 /
  1000 / 200 nits, L1 per scene, L6 4000/0.005, three CM v2.9 L2 trims (100, 600, 1000
  nits; the 100-nit trim lifts mids and desaturates a little). L8 is not authored yet.
- `generator.json`: the dovi_tool config (the authored metadata, readable).
- `manifest.json`: per scene the frames, L1, every patch rectangle and its source light
  (BT.2020 nits), and the trims (codes and decoded values).

Verified 2026-10-24: `dovi_tool info` on the extracted RPU reads profile 8, L1 3079 for the
mid scene, L2 targets 2081 / 2851 / ... as authored.

**Container (to do before playing):** ffmpeg 7.x copies the RPUs but writes no DV
configuration box, so Infuse / tvOS may not engage DV. Mux with one of (verified tools,
official releases):

- GPAC MP4Box: `MP4Box -add dv-synth-p81.hevc:dvp=8.1:xps_inband -fps 23.976 -new dv-synth-p81.mp4`
- MKVToolNix: `mkvmerge -o dv-synth-p81.mkv --default-duration 0:24000/1001p dv-synth-p81.hevc`

Check with `ffprobe` (a "DOVI configuration record" side data line) or MediaInfo
("Dolby Vision, Version 1.0, dvhe.08...").

## Steps (owner present, about 30 min)

1. Copy the muxed file to a share Infuse can read; Apple TV: Match Dynamic Range on.
2. Integral 2 EDID = **LLDV** (low-latency DV block), target = the value VP's profile uses
   (`sdr_target_nits`, 100 in the cinema profile) so VP adds no second tone map; record
   10-20 s per scene (raw recording).
3. Integral 2 EDID = **TV-led DV**; tunnel switch on; record the same; repeat with
   `dv_trims: on`.
4. Claude: align by scene, measure the manifest patches in each recording, report dE ITP
   and luminance ratios: VP (trims off / on) vs the Apple TV's LLDV picture.

## Limits

- LLDV is 12-bit (or 10-bit) YCbCr 4:2:2 PQ to the EDID target; the decode is not the
  question, the mapping is. The Apple TV's DM version (CM v2.9 vs v4.0 handling) applies.
- Authoring L8 (CM v4.0 trims, target display index via L10 / predefined targets) is the
  next extension of `generator.json`.

## DV metadata fidelity switches: the owner's A/B (R2-FIX-DVFID, 2026-11-28)

Evidence status (searched 2026-11-28): this machine holds NO captured Dolby Vision tunnel or LLDV picture of a
real title. The local test-clip folder holds the public dovi_tool test RPUs (metadata only, Dolby-authored CM v2.9 / v4.0 XML
converted to RPU; no pictures) and the dv-synth-* work folders hold VP's own synthetic corpora. The "JND before / after"
figures in the DV-FID Tier 1/2 suites therefore measure VP against VP's own model of Dolby's mapping
(model-consistency checks), not fidelity to Dolby. What the public RPUs do show (all frames of the 37 fixtures):
L9 source_primary_index 0 (P3-D65) in 1,064 frames, 2 (BT.2020) in 2, custom (255) in 24, never 3-8; L8 targets 1, 48,
25 / 28 / 20 / 255 (the last three only with an L10 block; index 20 is ~400 nits there, not a preset); ms_weight 2048
in 803 of 828 L8 blocks and 1,531 of 1,548 L2 blocks; L254 dm_version_index 2 everywhere; L11 whitepoint 0 everywhere.

Each switch (VP-V > Colour > Advanced > "Dolby Vision metadata (under test)", all off by default) is judged ALONE
against the Apple TV's certified LLDV picture of the same title, in this order (most picture impact first):

1. `dv_l9_primaries` (titles mastered on P3-D65: almost all; changes saturated colours only).
2. `dv_l1_authority` with `peak_detection` as configured (changes highlights; watch a title with bright specular
   highlights - an under-reported L1 max clips them with the switch on).
3. `dv_l1_cie_y`, then `dv_scene_refresh_reset` (cut behaviour; ingress line shows resets and suppressed resets).
4. `dv_l8_targets` (+ `dv_l8_gamut_match`) on a CM v4.0 title, `dv_trims_ictcp_hue` (Dolby-style curve only),
   `dv_trims_tone_chroma` (Dolby-style curve only), `dv_ms_weight`, `dv_l3_scene_min` (Dolby-style curve only),
   `dv_l5_bounds` (LED APL at the start of a letterboxed title), `dv_l11_whitepoint` (appearance on),
   `dv_resync_relatch` (resync on).

Capture procedure per switch (about 10 min per switch once the chain is set up; owner present):

1. Pick 3 titles: one bright HDR action title (highlights), one dark title (shadows), one saturated animation; note
   a 20 s segment of each (chapter + time).
2. LLDV reference: Integral 2 EDID = LLDV at VP's profile target; Apple TV Match Dynamic Range on; VP raw recording
   (`VP_RAW_CAPTURE_PATH`, Ctrl+Alt+W) of each segment. Once per title (the reference does not change).
3. Tunnel: EDID = TV-led DV, tunnel on; record the same segments raw. Once per title.
4. Render the tunnel recording twice per switch, off and on, through
   `DvAutotestGpuRendersTunnelCorpusForLldvCompare` with `VP_TEST_DV_RENDER_EXTRA="[vprenderer.Default]\n<switch>: on"`
   (and without it), into two folders.
5. `python tools/dv_compare/dv_lldv_vs_tunnel.py --lldv <LLDV rec> --tunnel <tunnel rec> --tunnel-render <folder>
   --out <report>` for each folder; keep the switch only if Delta E ITP against LLDV drops on all three titles and no
   scene gets worse by more than 1 (the owner also views both renders blind, labelled A / B).
6. Record the verdict in the owner question window; turning a switch on by default is a separate owner decision.

Additions from the independent opus review (2026-11-28) - each one is part of the procedure, not optional:

- **Smooth motion and deinterlace off** for every capture and every render. Bill's temporal renderer keeps its own
  history of the picture metadata, so while it runs dv_l1_authority, dv_l1_cie_y, dv_l3_scene_min, dv_l9_primaries
  and dv_scene_refresh_reset are held (no effect). Before scoring, check that the ingress line (Ctrl+I) shows
  "DV metadata (under test): <switch>" and no "held off".
- **Noise floor.** Render the tunnel recording twice with the switch off (or capture twice) and measure the off-vs-off
  Delta E ITP. Keep a switch only if its gain against LLDV is larger than that noise, not merely "lower".
- **Matched targets.** The LLDV target (EDID peak, minimum and primaries) must equal VP's mapping target; record both
  in the report. A different target makes the curve difference swamp the metadata effect.
- **Frame alignment.** The two recordings come from separate playbacks: match frames by a cut or the compare script's
  content alignment, and say which. Exclude subtitles, menus and letterbox bars from the score.
- **Random blind order.** Per title, a random A/B order that the owner does not see; "off" is always one of the two.
- **Profile parity.** Render with the owner's live profile and tier (the VideoProcessor.cfg in use), not the harness
  defaults.
- **Dependent switches.** `dv_l1_authority` needs `peak_detection` on to mean anything; `dv_l3_scene_min`, `dv_ms_weight`,
  `dv_trims_ictcp_hue` and `dv_trims_tone_chroma` need `dv_tone_mapping dolby_style` (if `dv_trims_ictcp_hue` is enabled
  under `dv_tone_mapping libplacebo`, Ctrl+I visibly notes it is inactive); judge `dv_l1_cie_y` after `dv_l1_authority`'s verdict.
- **Title choice.** For dv_l9_primaries at least one title with saturated P3 colours.
- **Time.** About 20-30 min per switch for three titles (two GPU renders and a compare per title), not 10.
