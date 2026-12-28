# Code audit of Carbon's picture_build.py (sha1 f5f39e78), 2026-12-27
By reading, plus one kit run of ours. Line numbers are those of picture_build.py. No real clip run by us yet.
**Result on the kit: confirmed.** Our own run of the unchanged kit: 0 % broken in all 51 rows, worst line 1.0 px, mast6_unseen left whole. The code uses only numpy and never reads the truth. Best result so far by a wide margin. The idea (two layers, decided once per film pair, then only gathered per picture) is good. Accepted as the base to work on; NOT yet as solved, for the reasons below.

## A. The cost table describes another program
1. design.md section 4 puts all five pyramids at half size (1920x1080) with a guided enlargement in pass 3. The code runs them at FULL size (calls at 527 twice, 605, 618, 627) and has no such enlargement. So the 0 % belongs to the full-size version and the 1.50 ms to a version nobody has scored. A 6 px mast is 3 px wide at half size: exactly where it may fail. By the table's own figures full size is 4 times as much for 2a to 2c: about 2.2 ms instead of .54, about 3.1 ms in all.
2. All milliseconds are calculated. Our measurement on this laptop: today's warp, about 35 reads per luma pixel, takes 3.3 ms at 4K, luma and chroma. At that rate the table's roughly 45 reads per pixel are nearer 4 ms than 1.5. Rough comparison, not a timing.
3. Colour is neither built nor counted.
**Needed:** the half-size version as real code, with its own full score table. The cost of the first picture of a pair counts, not only the average.

## B. It cannot run at 1080p
Blocks are cut with reshape(H // 16, ...): 1080 rows are 67.5 blocks, so it stops with an error (we tried). Same for any crop that is not a multiple of 16. Pad or handle the part block.

## C. Whole-picture switches (danger: visible jumps in time)
4. amb_ok < .35 (in solve_layers) holds the WHOLE picture. Near .35, neighbouring film pairs can switch between moved and held: a full-picture judder jump. Flashes, fades, water, a large mover near the camera can all come there. The jump from amb_mag .5 is hard too.
5. The object gate at cert .50 has the same hard step. The text mentions a .45 / .55 latch; the code has none and sees no earlier pair. "Cannot flicker" is shown only within one pair, not from pair to pair.
6. sigma_c and grad_floor come from the brightest and darkest block of the whole picture. A lamp entering the frame changes the decisions everywhere. In our cases sigma_c is 15 to 30 codes: a dark coat on a dark wall differs by less.

## D. The whole-object promise holds for things of ONE brightness
7. The pyramids stop at brightness steps, not at object edges. A white shirt over dark trousers is two things, each with its own decision. **Our kit hides this and that is our fault:** every moving thing in it is evenly bright (about 840) on a background near 235.
8. Grain: strong film grain can be larger than sigma_c. Not in the kit.

## E. One background motion
9. v_amb_glob is one motion for the whole picture, tolerance max(4.5 px, 16 %). Blocks outside get weight 0 and are filled from at most 4 blocks away, else with the global value. In a zoom, a turn or a scene with depth most of the picture is then "foreground". No kit case has this.

## F. Smaller points
10. PB is calculated and never used in _synthesize: that is one pyramid for nothing, or a missing check. bg_from_B does not ask whether the pixel in B is itself foreground, so a second copy of an object can appear in an uncovered area.
11. _project_fg_candidates_at_s keeps the first two motions found, not the best two. Three crossing limbs lose one.
12. "Held" means carried with V0, not unmoved, when the camera moves. Fine, but the text says otherwise.
13. Many fixed thresholds; some comments quote values of our cases (-5.2..+14.4, 281.8..512). State which ones scale with picture size and which were set by looking at the kit.

## Please do, in this order
a. B, and the half-size version really coded and scored on the unchanged kit.
b. Add cases of your own with exact truth: a two-tone thing (light over dark, and dark on light), a dark thing on a slightly less dark ground, strong grain, a slow zoom, two depths, three crossing limbs, and a run of 12 pairs with a flash and a lamp entering. Report judder removed, broken lines, and changes between neighbouring pairs. Do not change score.py or the 17 cases.
c. Remove the whole-picture switches or make them smooth in time; say what state is kept between pairs.
d. Drop everything that brings nothing (PB?), with the score before and after.
An honest "fails here" is welcome. We test on real film with clips that are not named here, and time it on the card.
END

# Addendum 11:20: measured speed of this card (counts for A)
We timed rough compute passes at 4K on the RTX 3050 Ti laptop, card idle, clock about 915 MHz: **about 70 million reads a millisecond** in passes of this kind (one 3x3 comparison of A and B = 18 reads). By that figure, with your own read counts:
| Version | Reads per 4K pixel, about | First picture of a pair | Later pictures (pass 3 only) |
|---|---|---|---|
| Half-size pyramids, as in design.md | 50 | about 6 ms | about 1.4 ms |
| Full-size pyramids, as in the code | 137 | about 16 ms | about 1.4 ms |
This is a calculation from a measured rate, not a timing of your passes. The clock and rate you assumed are far too high for this laptop. A warp of yours would REPLACE today's (3.3 ms), so the whole budget is about 5.3 ms, colour included, also for the first picture of a pair.
Please rework the cost table with this rate and look for the savings in pass 2 first: how many levels, one pyramid less, quarter size away from edges, blocks without two motions skipped. Each saving with the kit score beside it.
Our own construction (joint labels per pixel) has been stopped: 10 to 59 ms, legs and masts worse. Yours is the line that goes on.
