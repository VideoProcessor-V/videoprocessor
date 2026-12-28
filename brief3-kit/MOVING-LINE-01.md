# MOVING-LINE-01: why the edge of the sliding bar breaks and jumps (27 Dec 2026)
**INTERIM, part 1 only.** No repair was built or tried. Parts 2 and 3 are not started.
Scratch only: worktree D:\codex\videoprocessor\ml-lines (279875dd0 + me-edges.patch + my test changes, plan\ml-lines.patch), tools and results D:\codex\reviews-scratch\moving-line. Nothing committed.
Test pictures are drawn by the real shaders on the NVIDIA card with real NVIDIA vectors, unless "copy" is written. Copy = mirror.py, equal to the real shader to .02 codes on this bar.
"Shift" = part of the way to the next film frame. "Error" = edge position against the exact path. "Broken" = share of edges with a step over 1 px along their height.

## Worst first
1. **Better vectors alone cannot cure this.** I gave both real picture makers correct, known vectors for a bar that slides 28 px a frame over a still picture:

| Real shader, known vectors, shift .8 (should move 22.4 px) | Trailing edge off by | Leading edge off by |
|---|---|---|
| De-judder | **22.5 px: it does not move** | 19.2 px |
| Interpolation | .1 px | 5.7 px (11.3 at shift .6) |

   With a true vector for every single pixel (copy) the de-judder bar does not move at all, on either edge. The coordinator's one-line model is right. Reason: the picture maker asks "what moves HERE?" at the place to be drawn. In front of the bar that is the still background; behind it the old bar is left standing.
2. **What the owner filmed is the de-judder of 22 December, and it is reproduced.** The code of c51ed0f3d gives the same shapes in the same film frames (frame 9: strip left in the flat band and a full-height strip right; frame 10: the notches; frame 12). Compare look\dj22_08.png with the phone frame look\ph_crop.png.
3. **Since then it is much better on this bar, not cured.** 24 December's code (not be2f0f118) did that. Still broken today: 17 % of the edges at shift .8.
4. **The cure of 24 December suits this bar only.** On bars over a still or flat background today's de-judder does not move the bar at all (error 100 %). An upright-moving bar is broken in 22 to 89 % of the edges.
5. **At 4K today's code is worse than at 720p.** The soak bar: broken in 53 % of the edges at shift .8, up to 19 px. FillV210 at 4K: 63 to 71 % broken, already at strength .25.
6. **The jump from the last frame (31) to the first (0) is not seen as a cut** by the matcher, in both paths. See "Cut".
7. **The bar's freeze and 5-frame jump is a separate fault**, only in the three de-judder runs. Cause inferred, not proven. See "Jump".

## Which part of the video is what (bar and marker read from all 355 phone frames; order of runs from the test)
| Video | Run | Picture maker | Seen |
|---|---|---|---|
| 0.8 to 1.9 s | LiveDj-05, strength .5 | De-judder | Broken; frozen at about frame 14 until the end |
| 2.3 to 3.5 s | LiveDj-10, strength 1.0 | De-judder | **Worst**: slivers on both edges; freeze, then 5 frames at once |
| 3.9 to 5.4 s | LiveDj-05-Extra, .5 | De-judder | Broken; freeze, then 5 frames at once |
| 5.7 to 7.1 s | LiveInterp-Always | **Interpolation** | Nearly clean, even steps; torn picture at the end |
| 7.5 to 10.3 s | LiveInterp-CamFastObj | **Interpolation** | Nearly clean, even steps; first wrap clean, second torn |

So the clean and the broken runs differ in the picture maker. The names of the runs are inferred from length and order; the picture maker is confirmed by the shapes.
The 4K soak bar with "interpolation always + strength 1.0" is also drawn by the de-judder: at 24p on 60 Hz it has the right of way (read in InterpolationPolicy.h and DejudderPolicyRunner.h).

## The owner's bar, 1280x720, frames 0 to 31, player settings
| Picture maker and code | Shift .4: mean error / broken / detached strips | Shift .8 |
|---|---|---|
| **De-judder, 22 Dec** | 7.7 px / **81 %** / 44 % | 16.9 px / **70 %** / 47 % |
| same, block search only | 7.8 / 76 % / 30 % | 16.6 / 69 % / 44 % |
| **De-judder, today** | 1.2 / 9 % / 0 % | 1.9 / 17 % / 1 % |
| same, block search only | .7 / 0 % / 0 % | 1.3 / 0 % / 0 % |
| Interpolation, 22 Dec vectors and code | 1.2 / 13 % / 4 % | .9 / 23 % / 13 % |
| Interpolation, today | .3 / 6 % / 0 % | .4 / 11 % / 0 % |

(Error = the 95 % value of each edge, averaged.)

## Vectors or picture building?
**De-judder, 22 December (the video).** The matcher forced every block that looks the same in both frames to "still, trusted" (STILL_ZERO). The inside of the bar and the flat band became 0 while the edge moved 28.
- That fed the weakness in point 1. With faultless vectors that only call the flat band still, the real shader breaks 72 to 100 % of the edges (shift .4 and more), up to about 20 px: as large as the video's fault. So picture building is enough to make the whole size of it.
- With one and the same vector everywhere the real shader is right to .1 px. So vectors can hide it, but only when bar and surroundings move alike.
- What cured it later: the vectors, not the look-up guard (copy: 22 Dec vectors 81 to 83 % broken with or without guard, today's 19 % with or without). By code, the test for "still" now needs structure in both directions; the other changes of that day are not separated.

**De-judder today, what is left on this bar (copy, shift .8):**
| One thing changed | Mean error | Broken |
|---|---|---|
| As shown | 2.15 px | 18 % |
| Strength rule off | .90 | 18 % |
| ... and true vectors | .08 | 0 % |
| ... and no pixel weights | .44 | 5 % |
| ... and no landing check | .90 | 12 % |
| ... and neither | .43 | **0 %** |

- More than half of the error is the strength rule: after standstill it climbs .25, .5, .75, 1.0 over four frames. At 4K it also swings between .74 and 1.0 while the bar moves.
- The rest starts with vectors wrong by 1 to 4 px. The two safety checks then turn a small error into a large one: they hold part of the edge at its old place. **All breaks come from these checks.**

**Interpolation.** Trailing edge right with known vectors, leading edge wrong by up to 11 px over a still picture: that part is picture building too. On the owner's bar it is hidden because today's vectors are alike everywhere.

## 4K and the second pattern (today's code)
| Pattern | Result |
|---|---|
| Soak bar, 4K, strength rule off (copy) | Mean error .73 / 1.15 / 1.69 / 2.46 px at shift .1 / .2 / .4 / .8; broken 8 / 21 / 26 / 53 % |
| same, true vectors | .06 to .08 px, 0 % |
| same, every third NVIDIA pair missing | No more breaks than with all pairs (49 against 58 of 320). **Switching sources is not the cause** |
| FillV210, 4K | 3.3 to 4.7 px, 63 to 71 % broken at every shift |
| FillV210, 1080p | Whole, but **not moved at all** (error = the full shift) |

At 4K the matcher works at half size, so its blocks are really 32 px. In flat areas it trusts vectors ten times too long (280 px instead of 28), because everything fits there. Along an upright edge it trusts any up-and-down part (up to 20 px).

## Was be2f0f118 a real cure?
- It changed the interpolation only. The video shows the de-judder. So it could not cure what the owner saw.
- On interpolation it was real but partial: with the vectors of 22 Dec, broken edges at shift .8 went from 26 to 11 %, strips at .6 from 36 to 14 %.
- **It was undone the same day.** The interpolator of 22 Dec again gives 23 % and 36 %. Today's shader gives, on today's vectors, the same numbers as before be2f0f118. By code: 9b5ff04e7 took its main condition out (sweep W06 F4 says the same).
- General? Other bars, today's vectors: it changed only the very fast bar (50 px) and, a little, the upright-moving bar over a still picture. Nothing for bars over still or flat backgrounds.

## Other bars, today (shift .4, mean error / broken)
| Bar | De-judder | Interpolation |
|---|---|---|
| 160 px to the left; 32 px; 8 px; waves move with the bar | .1 or less / 0 % | .1 or less / 0 % |
| Slanted 20 degrees; 50 px a frame | .2; .1 / 0 % | .2; .1 / 0 %; 6 % |
| Moving upwards | 6.8 px / 72 % | 8.0 px / 61 % |
| Over a flat grey picture | 11.1 px: held / 11 % | 11.2 px: held / 0 % |
| Over a still picture: 160, 32, 8 px | 11.3, 7.0, 7.0 px: **not moved** / 0 % | 11.3, 6.9, 7.2: not moved / 0 % |

The last row has its own cause: when the picture as a whole stands still, the matcher skips its search and keeps the old zero vectors, so it never finds the moving thing. A repair (F101) exists, but it works only when the grain level is known, and my host gives none. Whether the player does is not tested. **If not, a moving person in front of a fixed camera gets no de-judder.**

## Cut
Frame 31 to frame 0 moves the bar back 863 px. The matcher trusts 69 % of the blocks (block search 41 %), above its limit of 25 %, so it warps and draws a torn picture. Sweep W09 F1 is right. In the video the first wrap was clean and the two wraps at the end of a run were torn; why the scene detector caught one is not known. A film cut between two similar shots could do the same: inferred.

## Jump
- Held for 3 phone frames, then about 5 film frames at once (3.27 to 3.37 s and 4.93 to 5.07 s). The two interpolation runs have no such freeze.
- It happens when the test asks for its own screen capture (film frame 17 or 18 sent, frame 12 to 14 on screen). Only the de-judder runs also have render-ahead on. **Inferred:** the capture stalls the loop and the queue is thrown away. Needs a player run with and without capture; that needs a window, so after 22:00.
- Smaller jumps are built in: the de-judder shows each film frame's first refresh unmoved. At strength 1.0 the steps are then .4, .4, .2, .6, .4 of a film step instead of .4 each: about 6 px off at 28 px a frame. From code (F102), calculated, not measured.
- Not separated yet: the test's own source falling behind at 4K, show times, scaling after the warp.

## The Gemini sweep, tested
| Claim | Verdict |
|---|---|
| W04 F1 strip and gap at the trailing edge | **Right**, seen in the real shader |
| W04: partial weights are mixed (pixelTrustMotion false) | **Wrong**: the default is true (DejudderWarp.h:421) |
| W04 F3 look-up guard is one-sided | Right in code; no effect on this bar |
| W09 F1 wrap not seen as a cut | **Right**, measured. F2 (scene detector) not tested |
| W11 F1 still neighbours pull the de-judder's edge back, interpolation leaves them out | Fits the numbers; not isolated |
| W12 the test cannot see a broken edge | **Right**, read in the test |
| W06 F4 be2f0f118's condition removed | **Right**, and measured |
| W05 F2 leading edge refused in interpolation | Fits point 1 (up to 11 px); not isolated |
| W05 "no occlusion mask in the plain run" | Makes no difference on bars over a still picture |
| W03 F1, W02 F1 smoothing and penalty give the edge block 0 | Not seen in this bar's vectors; not tested elsewhere |

## The check that would have caught it
Every shown picture, both edges, every row: (1) exactly two edges in each row; (2) each within 1 px of the exact path; (3) no step over 1 px along the height; (4) step from picture to picture as the exact path; (5) after a wrap, one whole frame or the other. For both picture makers, with at least: the bar over moving waves, over a still picture, over flat grey, moving upwards, slanted, 8 px wide. meas.py, hwm.py and gm.py do 1 to 3 already. **It must include the bar over a still picture; the present bar hides the main fault.**

## What this means for the repair (proposal, nothing tried)
The picture maker must ask "which moving thing LANDS here?" and take uncovered background from the next frame. Both were rejected in October and in MOTION-EDGES-01 because of holes in the horse's legs and lost masts. Those trials chose per pixel, by which vector fits best. The new one must differ in this:
1. The moving thing is carried as a whole, with one decision along its connected edge, never pixel by pixel.
2. The next frame is used only where a carried thing has left and nothing lands. Elsewhere never, so no grain is averaged.
3. Where that is not clear, the whole thing stays unmoved, not a part of it.
Whether this keeps legs and masts whole is open. It is the first thing to test on Jockey and YachtRide.

## Files
gen.py, gen2.py (patterns), meas.py, hwm.py, gm.py, exm.py, fillm.py, soak.py (measuring), iso.py, iso720.py, two.py, exact.py (one cause at a time), phone.py (video), seq.sh, hw*.sh, ex.sh, last.sh (runs). Vectors of every run in out\; the pictures are deleted, the scripts make them again.
