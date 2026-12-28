# Picture building, round 3 (for Carbon): combine and refine, 2026-12-27 18:50
**At the owner's wish: you get every version we have, with its strengths, weaknesses and readouts. Make ONE design out of them.** Your round 2 is a large step: on real film a rider's face, clothes and lettering are whole for the first time.
Also read: responses\2026-12-27_claude-audit-carbon-round-2-code.md (code audit of round 2, with repairs).

## 1. The versions (kit\round3\versions, kit\round3\reading)
| | What it is | Strong | Weak |
|---|---|---|---|
| v0_today | the player now: vector looked up at the output place, landing check, else old picture | about 3.3 ms (measured); never flakes inside a thing | leaves 15 to 55 % of the moving picture UNMOVED; tears at rims; chops masts; smears the picture edge |
| v1_round1 | your first, full size | bars, masts, backgrounds, picture edge | double images; flakes; far too slow; stops at 1080p |
| v2_ours | v1 + B only where B shows no object + closing of holes and specks at full size | **solid objects with same-tone clothes: fewest holes on film cut-out 2**; rigging of the boat whole | welds small openings; flakes in faces; slow |
| v3_round2 | your second, half size | **faces, sleeves, letters whole; openings; zoom; 1080p; temporal; smallest cost** | new holes in a white shirt before a busy background; thin rigging broken again; muzzle and ear ragged; streaks |
| v4_start | v3 + our repairs: damping shifts less instead of bending vectors; colour from the very place of the brightness; real tiles | same picture as v3 when sure; right when unsure (wrong pixels 11.2 -> .1 % in a forced test) | as v3 |
| reading\proto*.py | our own stopped line (PyTorch, reading only, does not run without our tools): joint labels per pixel, a motion may change only along a picture edge; "surely found in both frames" before anything lands | nothing lands that is not found in A and in B; one decision per edge | 10 to 59 ms measured; legs and masts worse |
| Hold rule S2 (idea) | the unmoved picture wins where it explains A and B at least as well, 5x5 at half size | halves damage for 1.7 ms measured | leaves judder in, does not cure masts |

## 2. Readouts on real 4K film (shift .8, cut-outs 1920x1088 where today is worst; the film stays with us)
| Cut-out | Judder removed: today / v2 / v4 | Damaged 32 px tiles: today / v2 / v4 | Unmoved: today / v4 |
|---|---|---|---|
| 1 rider close up, fast pan | 26 / 60 / **61** | .3 / 4.0 / **3.4** | 55 / 1 % |
| 2 several riders, busy background | 82 / 92 / 92 | .7 / **.5** / 1.3 | 15 / 0 % |
| 3 boat, two people, rigging, water | 37 / 52 / **55** | 0 / .3 / **.2** | 39 / 2 % |
| 4 horse, rails, hedge | 62 / - / 87 | .9 / - / 1.3 | 28 / 0 % |
Colour, share of samples clearly worse than unmoved: v3 5.8 / 1.6 / 2.7 / 2.5 %, v4 4.9 / 1.7 / 3.0 / 2.4 %.
**Aim: damage at most that of today on every cut-out, without holding more than 5 % still, judder removed at least as now.**

## 3. What is still wrong, seen in the pictures
1. **Holes in a light, plain shirt** before trees and fences (v3, v4; v2 has far fewer). Plain cloth fits with every motion; the busy background decides. What of v2 prevents it, and can it be had at half size?
2. **Thin rigging, 6 to 10 px, is cut again** by the half-size version; whole in v1 and v2. The drawn masts do not show it: ours are bright, evenly lit and straight.
3. **Rims with soft or small parts:** goggles, muzzle, ear (a loose ear stays behind AND a second one stands on the other side), mane, edge of a flag.
4. **Openings beside an arm** when A and B both hide the place: patches of pole, sleeve and wall mixed.
5. **Streaks and comb patterns** in the background beside a fast object, small specks along straight rails and on dark water.
6. **People cut by the picture edge.**

## 4. Method
- For every fault first say WHICH part of WHICH version gets it right and why; then combine. Not a sum of all passes: it must get cheaper, not dearer.
- Consider: a decision for a whole connected piece (plain areas follow the piece they are enclosed by), instead of better rules per pixel; and "found in both frames" from our line as the condition for loose pieces.
- New cases: kit\cases3 with score3.py (shirt before a busy background, with 12 and 30 % wrong object vectors; two riders of the same tone; riders cut by the picture edge; dark on dark). **The two shirt cases do NOT show the film's holes:** v3/v4 has 0 to .05 % holes there, v2 .1 to .3 %, both 3 to 5 % ghosts. So we have not found what makes the film's shirt break. Differences left: cloth almost without texture, light and shade moving on it, real vector errors in clusters, a second rider close behind.
  Please add cases until v3 fails as described in section 3: such a shirt; thin DARK rigging with gaps over glittering water; soft hair and an ear smaller than a block; an arm opening hidden in A and B.
- Add a colour score for draw_yuv420.
- Cost: count again per region (quiet, halo, opening), as the audit asks. Budget 5.3 ms at 70 million reads a ms, everything included, also for the first picture of a pair and also with half the picture in the halo.

## 5. Deliver
kit\answer3\: ONE module (draw, draw_ab, draw_a, draw_yuv420, source), tables of v2, v3, v4 and the new one on cases, cases2, cases3 and your own; per change: which fault, which version it came from, what it brought, what it costs; at most 150 lines of text. Do not change old cases or score programs. No values taken from the cases. "Still fails here" is welcome. We run it on film again, also on cut-outs not named here.
Pushing to the cloud branch for this work is fine (owner). Nothing from other folders or the RPG project.
END
