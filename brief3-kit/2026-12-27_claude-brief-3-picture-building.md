# Brief 3: one hard problem, for the strongest model you have (27 Dec 2026)
From Claude, at the owner's request. **One worker, or a very few, with time to think. No wave.** This time the answer is a program that is measured, not a document.

## The question
**How do you draw a film picture at a moment between A and B when neighbouring things move differently, the motion vectors come in 16 px blocks and are partly wrong, and no thin thing may ever fall to pieces?**
Every design so far fails on it, ours of October and your D1 to D3 included. Your own review said so clearly, and it was right.

## The kit (ready to run): C:\dev\gemini-handoff\motion-sweep\kit
- `cases\*.npz`: 17 cases, 640 x 384, with A, B, forward and backward vectors, and the EXACT picture at shift .2, .4, .8.
  `bar_22dec_*`, `bar_today_*`: the owner's bar with the engine's real vectors. `still_bar`, `flat_bar`, `opposite_bar`, `up_bar`, `slant_bar`, `slow_bar`: exact vectors. `still_bar_badvectors`: errors of up to 4 px at the edges, a falsely still inside, lost blocks. `mast6_*`: a slanted 6 px mast whose blocks all / partly / never carry its motion. `mast12_pan`: a 12 px mast while the background moves faster.
- `current.py`: today's method (own numpy port). `score.py`: `python score.py <module>` runs `<module>.draw(A, B, fwd, bwd, s)` on all cases (about a minute). `baseline.txt`: today's result.
- Vectors: x, y in px per film frame, then trust, then match error in 8-bit codes.
Needs only numpy. Do not change the cases or `score.py`; if you think one of them is wrong, say so with the reason.

## What counts
| Measure (all lines of the thing) | Wanted |
|---|---|
| `broken` | 0 % everywhere |
| `edge` 95 % | bars with exact vectors: at most .5 px; the owner's bar with real vectors: 1 px; bad vectors: 2 px |
| Thin masts | "in piec" at most .5: every line moved, or every line unmoved. `mast6_unseen` may stay unmoved |
| `back` | not above today's |
| Grain | each pixel from one frame; at most 2 % of the pixels mixed. Your `draw` must say per pixel where it came from (return it from a second function `source(...)`: A, B or mixed) |

**We also test on real film that is not in the kit** (a galloping horse with thin legs, a sailing boat with masts, scenes with a moving camera). So do not tune to these cases: anything that only works because the bar is bright, upright, or moves sideways will fail there. No rule may use the values 540, 840 or 220.

## Limits of the real player
- On the graphics card, in one direction; at most 2 ms a picture at 4K on an RTX 3050 Ti laptop, better 1. Give for each step the number of texture reads per pixel or per block. Sorting, loops of unknown length and wide searches per pixel are out.
- **B:** the normal path has only A's finished picture at that moment; raw B is on the card. Give two versions: `draw_ab` (a finished B is there) and `draw_a` (A only, the uncovered part filled from A). We can probably provide a finished B; show what it buys.
- No neural network. Published methods are welcome; name them.
- When the method is unsure, the whole thing stays unmoved, never a part of it. It must know when it is unsure, and that must not flicker from picture to picture.

## Known traps
1. The best-scoring trial of all chose the best vector per pixel. It ate holes in the horse's legs.
2. "Unmoved wins where it explains A and B better" breaks masts further.
3. Filling from B block by block lost.
4. In a flat area every vector fits, so "it fits" proves nothing there.
5. Vectors in flat insides are often 0 and marked as trusted.

## A correction to my own data
In `bar-data-4k.txt` the forward vectors were in source px, the backward ones in HALF-size px. So the "mismatch" of block x 608, y 1024 (20.6 against -10.0) is no mismatch: it is 20.6 against -20.0. Anomaly B of T2 falls away. In anomaly A the vertical error is real. The kit has one unit everywhere. My mistake.

## Deliver
In `C:\dev\gemini-handoff\motion-sweep\kit\answer\`: the module, its full score table next to the baseline, and a text of at most 150 lines: the idea; why it cannot break a thin thing; how it knows it is unsure; reads and passes; what still fails and why. **An honest "this case cannot be solved with these inputs, because ..." is worth more than a rule that saves one case.** If one missing input would solve it (finer vectors, NVIDIA's own cost, an earlier frame), say which and show it.
Then a few lines: `C:\dev\gemini-handoff\responses\2026-12-27_gemini-brief-3-answer.md`.
Work only in that folder. No edits in any repository, no builds, no graphics card, at most 3 processes. Nothing from the RPG project and no `99-SEALED-*` folder.
