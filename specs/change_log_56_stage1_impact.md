# Answer on the audit findings against stage 1, 2026-12-31 14:44 (change log 56)
**LEAVE STAGE 1 UNTOUCHED.** Finish the stage 2 repairs. Thank you for bringing this up before the hand-over.
| Finding | Verdict |
|---|---|
| S1-1 cache | **False alarm in effect.** `STATION_CODE_FILES[3]` lacks the files, but `cache.py` hashes `focus_face_hook.py`, `blur_width.py`, `focus_edge_switches.py` through `ext_paths` as soon as one of the three switches is on (block after "use_face_whole = ..."). All our pictures were drawn with `cache=None` anyway. No change |
| S1-2 outer limit | **Real and large, but the proposed repair is WRONG** (below) |
| S1-3 crowded edges | Possible, small for our cases (outline from the labels). Matters in stage 2: fine texture must not count as "unknown" |
| S1-4 | No effect, agreed |
| S1-5 | Known, stage 2 / 4 |

## S1-2 measured on the reviewed frames (frozen stage 1 code, `audit-C\outer.py`, `outer2.py`; votes reproduce: O16 163 / 84 and 133 / 56)
Votes whose edge width lies more than .1 gap OUTSIDE both sides: O16 49 % and 58 %, O05 73 % and 70 %, B21 86 % and 89 %, B20 72 %.
Rejecting them would turn the HAND the wrong way: O16 frame 4 from 163 / 84 to 45 / 80, frame 5 from 133 / 56 to 26 / 56. The hand IS in front (seen).
Why: nearly all of them are WIDER THAN BOTH. O16 frame 4: hand 2.54, jacket .83, edge 6.05: 118 of 122 say "hand in front", rightly. An outline cannot be wider than the blur of the thing it belongs to; a sharp jacket (.83) cannot own an edge of 6 px. The hand's own width is read too small (skin, few inner edges, smear taken off), not the edge wrong.
**So the limit must be ONE-SIDED and carry the uncertainty of the sides:**
1. Edge wider than both: strong evidence AGAINST the sharper side as owner; for the blurrier side only as far as its width is trusted (spread, number of inner edges).
2. Edge narrower than both: evidence against the blurrier side, weak.
3. Between: as now, weight by distance in units of the spreads of both sides, no fixed .20 or .60.
4. Not every wide course is an outline: B21 frame 3, edge 10.3 with sides 1.4 and .7, spread 5.9: 51 votes "in front", the frame before "behind". Smooth shading, not an edge: must be SILENT by its spread and by the course on both sides, not by a cap on the width.
5. Any blur counted, O16 votes 879 / 199 and 1092 / 219 for the hand: much clearer than lens blur alone (163 / 84). Expect the total width to be the main reading in stage 2 and lens blur the extra one; show both.
**Test for this in stage 2 (made pictures):** blurred thing with FEW inner edges before a sharp textured ground (side read too small): must say "thing in front"; the same as a smooth shading without a thing: silent. Red proof: symmetric rejection must fail the first.
**Do not tune on O16, O05, B20, B21:** made pictures decide, these four only confirm.
