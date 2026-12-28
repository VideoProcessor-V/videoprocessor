# Code audit of Carbon's round 3 (answer3/picture_build.py), 2026-12-28 04:50
By reading only; film test follows. solve_layers, the drawing, the opening fill, the clean-up and the noise estimate read line by line; pyramids and the block field in outline.
**Clean:** numpy only, no truth, no case names. **Best round so far as engineering:** each fault has a named cause, not only a new rule.
- Rigging: water glitter was taken for film grain (median), which wiped the vectors of thin dark blocks. Real cause, good find.
- Shirt: our "false halo" rule cut plain cloth where a second bright thing landed.
- It found a fault we had left in v4: at s = 1 the damping was skipped and B was shown.
- One source map for brightness and colour; one single read of the picture per pixel; real tiles; openings share one direction; reads counted by instrument, not by formula.

## 1. Must fix before the player
1. **Black bars. Most films have them, no case has.** (a) The grain level now comes from the calmest 20 % of the blocks. A 2.39:1 film has about 25 % black bars, so the 20 % point lies INSIDE the bars: grain comes out as nearly zero and every tolerance built on it gets too tight. (b) The background fit leans on the outer eighth of the picture; top and bottom are then bars that never move. Everything must work on the active picture only (the player knows its rectangle). Add cases with bars, with grain.
2. **Grain level:** the player already has one shared grain product. It must be an input here, not calculated again. Keep your own only as a stand-in in the test.
3. **The opening fill uses connected areas with a search tree (_find, unique):** a loop of unknown length, ruled out on the card. Use a fixed number of label steps or a vote per block. The dilation by the largest motion (max_disp_blk) also has no fixed bound.
4. **The clamped cubic (2x2) works on every moved pixel of the whole picture.** It takes away overshoot, so it can soften fine detail and grain peaks everywhere, not only at wires. Measure: grain energy kept (we need 90 to 95 %) and fine detail against the plain cubic. Better: clamp only beside a rim.

## 2. Cost: 4.2 to 4.5 ms is still a hope
The read count is now honest. But reads are not the whole time: our own camera has 21 million reads (.3 ms by the same rate) and MEASURED 1.63 ms, because of about 95 small steps. This design has four pyramids of six levels, tile lists, atomics and many passes. Expect clearly more than the count until it is timed. Please list every pass with its size and how many wait for each other, and merge what can be merged.

## 3. Watch
5. About 250 comparisons and 180 different constants in 3,150 lines. The kits given to you gain little (kit 3: ghosts 2.8 -> 2.3, 4.7 -> 4.4 %), your own new cases gain a lot (rigging holes 39 -> 1.7 %). Normal if they show the true fault; film decides. For each rule: what is lost when it is removed? Drop the ones that bring nothing.
6. Fixed sizes in px (32 px at the border, 6 to 11 half px boxes): right at 4K and at 1080p?
7. Still open by your own notes: limbs turning in a zoom (5 to 7 % holes), glitter itself, a mast the vectors never see.

## After our tests (28 Dec, 05:20): what of this holds
| Point | Tested | Result |
|---|---|---|
| 1 black bars | two of your drawn riders with bars added (25 % of the height) | **Harm far smaller than I expected:** same score within .3 points. With strong grain the tolerance does drop by a quarter (36 -> 27 codes). Our copy works on the active picture only: with aligned bars exactly the score without bars. Please keep it that way |
| 2 grain from outside | level given as input, 10 to 34 codes on rider_grain | works, score hardly moves (ghosts 1.6 to 2.0 %) |
| 3 search tree | replaced by 10 fixed label rounds | same scores |
| 4 clamped cubic | pan of grain over soft texture | **I was wrong:** the clamp costs only .5 to 1 % of the finest grain and prevents holes (rider_pan 1.41 against 1.65 %). Keep it |

## Real film, round 3 against round 2 (same six cut-outs, shift .8 or .5)
Judder removed about the same or a little more; damage lower on two (1.3 -> 1.0, 1.3 -> .9 %), higher on the close-up with the fast pan (3.4 -> 5.8 %).
**New fault, cause found:** a place hidden in A and OUTSIDE the picture in B has pb_at_bg near 0, so it is not a "deep double occlusion"; prefer_a_fb then copies A's rider: a second rider at the picture edge. Repair: hand 1.0 instead of pa/pb to _coherent_opening_fill where in_bg_A/in_bg_B is false. Damage 5.8 -> 4.9 %, copy gone, nothing else changes. Lowering .68 to .50 instead harms the boat.
**Still wrong:** patchwork where the background is hidden in BOTH frames; ear and goggles; small holes in the light shirt; one dark rope cut in places; people at the picture edge.
