# Code audit of Carbon's round 2 (answer2/picture_build.py), 2026-12-27 17:50
By reading only. Our film test comes after this. Nothing here was run by us.
**Clean:** numpy only, no truth, no case names or case values used. All round-2 points were really worked on: half-size pyramids are real code, 1080p and odd crops, colour, zoom, the certainty gate removed, openings, temporal state, honest failure notes. The structure is good.

## 1. Must fix
1. **Damping bends the vectors, not the shift (solve_layers, g_amb < .999).** V0, U0, V1, U1 are multiplied by g BEFORE the A/B comparison. With g = .6, A is compared with B at a place that is 40 % off, so object and background are told apart wrongly; and background from A (moved s*g*V) no longer meets background from B (moved (1-s)*g*U): the two are (1-g)*V apart, a seam of many px. Keep the vectors and damp s for the whole picture (s_eff = g*s; from B then (1-s_eff)).
2. **Colour does not follow the luma in two places (end of _synthesize_core).** uv_out ignores fg_from_B_mask: a limb rescued from B gets B's or A's BACKGROUND colour. And in filled openings (need_open_fill) luma comes from up to 104 px away, colour from the unfilled place. Neither kit scores draw_yuv420, so no table shows it. Needs a colour score.
3. **The opening fill takes each pixel from the nearest free ray by itself:** neighbouring pixels can jump between 8 directions and between A and B. That can give streaks and rays. One decision per opening, or at least smooth.

## 2. Cost table is too low
Counted in the code as written; tiles that can be skipped are said so.
| Part | Table | What the code does |
|---|---|---|
| 1c, object vectors | 6.1 reads | up to 31 candidates, each compared over the half-size picture, in both directions: about 15 plus the refinement where all are valid. In a picture full of moving people many are |
| 1b, 3a, block passes | .9 and .4 | 3a alone: 4 levels x 9 x 9 x 4 sub-blocks, up to three times (A, and B when used). Small tables in cache, but not free; our 70 million a ms was measured on picture reads |
| ROI | "38 % active" | the code uses ONE rectangle around all active blocks. Two people at opposite sides = whole picture |
| 3b-c, every shown picture | 11.3 | background from A and B with guards about 28; each of up to 3 object slots about 11; the same again for the rescue from B; openings up to 128 probes a pixel. About 8 where nothing moves apart, 60 to 90 inside the halo |
Rough, with half the picture in the halo: 4 to 5 ms for EVERY shown picture instead of 1.56, and more for the first. Not measured. Please count again per region (quiet, halo, opening), and make the regions real tiles, not a rectangle.

## 3. Smaller
4. The state is a module-wide default: two streams or a seek share it. Fine for the test, not for the player.
5. has_fg...any(), PA_h.max() <= .5, same_sign_frac > .55 with 12 codes: still whole-picture steps. Harmless or not? Say why.
6. In the kits holes went UP on 8 of 12 rows of cases2 (rider_zoom .35 -> .76, rider_grain .51 -> .77) while ghosts fell. Why?

## Our repairs, tried in a copy
- Point 1: vectors kept, shift scaled by g. Forced g = .6 on a pan: pixels over 40 codes wrong 11.2 % before, .1 % after. Please take this.
- Point 2: colour sampled at the very place the brightness came from (rescue from B and openings included). Better, no luma change. Please take this and add a colour score.
- Point 3: one offset per 16 px tile made ghosts worse on rider_pan (1.10 -> 1.46 %). Taken back. Still open.
