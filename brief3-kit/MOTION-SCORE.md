# MOTION-SCORE: October's judder score, today's engine, and the player (27 Dec 2026)
Tool: D:\codex\reviews-scratch\motion-score (README.md, TD-RULES.md)

## Worst first
1. **In the player at 4K the engine is starved.** 0 to 8 of 23 NVIDIA pairs arrive; in most runs the render loop loses 65 to 157 ms at a time. The test for it stays green. Section 1.
2. **The engine itself is not worse than October's:** 43.3 % judder removed against 41.9 %. Damage rose from .26 to .34 % of the tiles, nearly all on Jockey, all from one change (reciprocal check, 20 Dec). Section 2.
3. **Gemini's Beta test host does not link at HEAD,** and its seed helper gives up too early. So its new runner had never run. Section 2.
4. **October's damage figures were in the wrong unit.** ".40 / .35" are sums over 132 pictures; the real shares are .30 / .26 %.
5. **Stretched bar at the picture edge** in fast pans, up to about 280 px wide, in October too.
6. Not done: quiet-machine run; TD verdict (vectors are saved, td_score.py awaits the independent check).

<!-- PLAYER FEED -->
## 1. PLAYER FEED at 4K (HEAD 279875dd0, 27 Dec, 00:43 to 02:29)
**At 4K the NVIDIA pairs do not reach the matcher in time. At 1080p they do.** Real renderer, test harness, 24p film, numbers from the log. The log prints them once, after the first 24 estimates; the source switches were read over the whole 25 s.

| Run (warm shaders) | Frames given / pairs made | Used / missed | Taken from the render loop, mean / max |
|---|---|---|---|
| 4K, long run 1, early upload on | 64 / 43 | **5 / 18** | **157 / 473 ms** |
| 4K, long run 1, early upload off | 22 / 15 | **0 / 23** | **86 / 409 ms** |
| 4K, long run 2, on | 30 / 19 | 6 / 17 | 70 / 251 ms |
| 4K, long run 2, off | **0 / 0** | **0 / 23** | .06 ms |
| 4K, T1 run 1, off; on | 0 / 0; 30 / 14 | 0 / 23; 4 / 19 | .06; 65 / 236 ms |
| 4K, T1 run 2, off | 29 / 15 | 6 / 17 | 81 / 252 ms |
| 4K, diagnostic runs, on; off; on; off | 30 / 18; 34 / 22; 0 / 0; 35 / 24 | 7 / 16; 8 / 15; 0 / 23; 4 / 19 | 99; 122; .16; 130 ms |
| 1080p, 4 long runs and 2 test runs | 24 to 26 / 20 to 23 | **15 to 19 / 4 to 8** | .03 to 2.8 ms |

A film frame lasts 42 ms. In the 4K long runs the source flipped 9 to 15 times between engine and search, or never reached the engine (177 estimates in a row without a pair). There were 45 to 88 "drift correction drops" and up to 43 log lines of "queue overflow drop" per run; at 1080p 1 to 3 and none. The player does show it ("matcher only", "motion ahead P1", "frame analysis: producer behind").

**T1 passes with a dead feed.** Green in all three warm runs, with 0, 4 and 6 pairs used. In run 3 it never reached the 24 estimates and printed nothing. The audit's suspicion is confirmed by run. With cold shaders it failed, for another reason (below).

**Cause, part 1: proven, not a matter of load.**
- The matcher's input for NVIDIA is a shared half-size picture (P1), made on a background lane. At 4K the graphics-memory plan on this 4 GB card is over budget, and P1 loses its lane: "plan in render (over_budget)", 19 of 21 plans in the diagnostic 4K runs. At 1080p always granted. The load regulator never acted.
- P1 is a processor product, but it is charged to the card's memory (Products.h:699 has no SystemRam mark; P4, P7 and P9 have one).
- Without a lane the look-ahead decodes P1 **on the render loop** (VectorEngine.cpp, "Bug 4A"): 83 to 91 ms a frame on average tonight. About half the frames are refused at once instead; in one run all 549.
- **First bad commit, by code: 1e7e38660 (1 Dec, "Bug 4A").** Before it, no lane meant "the worker does it". 15 Nov (good) lies before, 19 Dec (0 pairs, 12 ms hand-off) after. Not confirmed by running the commits on both sides.

**Cause, part 2: seen, cannot be judged under tonight's load (80 to 100 %).** Two scratch experiments:

| Experiment | Render loop | Pairs at 4K |
|---|---|---|
| The line from before 1 Dec back (frame goes to the worker) | free, .12 to .15 ms | **0**: the worker now refuses a frame without P1, or needs 91 ms for it |
| P1 always gets its lane | free, .02 ms | **0**: the look-ahead waits 71 to 86 times, P1 does not come (2 runs) |

So part 1 alone is not the fix. Making P1 takes about 90 ms a 4K frame under load, twice a film frame. On a quiet machine it may be fast enough: the 12 ms hand-off of 19 Dec points that way. **Needs one run on a quiet machine**, with experiment 2.

**The cinema machine (RTX 3090, 24 GB):** part 1 should not occur there, because the budget is far larger. Inferred, not tested. Part 2 is open there too.

**Also**
- First start with cold shaders at 4K: no motion at all for 49 s (loaded machine). T1 gives each case 8 s, so on a cold cache it can only fail.
- With shipped settings the de-judder is off (audit, point 5). All this counts once it is on.

**What ran:** renderer built by me at 279875dd0. Harness test compiled from the same commit into a small DLL of its own, with one added long test (scratch only). Two cold T1 runs used Gemini's test DLL of 26 Dec 20:25. The diagnostic and experimental renderers differ only as in plan\final_player.patch.
**Files:** D:\codex\reviews-scratch\motion-score\player\ T1_run1-2 (cold), T1warm_run1-3, HDwarm_run1, LONG_run1-2, DIAG_run1-2, EXP_run1-2, EXP2_run1-2: each with run.trx and full.log.
<!-- PLAYER FEED -->

## 2. ENGINE SCORE, offline (night of 26 Dec)
**Step 1a, October's DLL: reproduced.** Search 41.33 (October 41.3), NVIDIA seed 41.86 (41.9), seed medium 41.24 (41.2).
**October's damage unit was wrong.** ".40 / .35 / .37" are sums of the damaged share over 132 pictures (its script printed "harm_sum"). Same sums now: .401 / .347 / .374. As a real percentage: **search .30 %, seed .26 %** of the tiles. RAFT: 4.06 %. Compare percentages only with these.
<!-- ENGINE TABLES -->
Cells: judder removed % / damaged tiles %. Rows like October: bilinear warp, D2, D4 and roll-off off.

**With the NVIDIA seed (as the player runs)**

| Version | October total | Film-like, October's way | Film-like, clips equal | All, clips equal | Bosphorus | ShakeNDry | YachtRide | crowd_run | park_joy | Jockey | ReadySetGo |
|---|---|---|---|---|---|---|---|---|---|---|---|
| RAFT, A only | **50.5** / 4.06 | 36.4 / 2.07 | 39.5 | 45.3 | 48.4 / 1.48 | 7.8 / .33 | 32.1 / 4.88 | 51.6 / .95 | 57.8 / 1.28 | 50.5 / 9.73 | 68.6 / 5.36 |
| October, old DLL | **41.9** / 0.26 | 32.2 / 0.16 | 34.5 | 38.2 | 50.5 / 0.06 | 8.7 / 0.04 | 26.9 / 0.31 | 38.5 / 0.37 | 48.1 / 0.21 | 34.8 / 0.50 | 59.9 / 0.40 |
| October 0dcf0f30f, rebuilt | **41.9** / 0.26 | 32.2 / 0.16 | 34.5 | 38.2 | 50.5 / 0.06 | 8.7 / 0.04 | 26.9 / 0.31 | 38.5 / 0.37 | 48.1 / 0.21 | 34.8 / 0.50 | 59.9 / 0.40 |
| before 20 Dec, ad53f5eff | **41.9** / 0.26 | 32.2 / 0.16 | 34.6 | 38.2 | 50.5 / 0.05 | 8.7 / 0.05 | 26.8 / 0.31 | 38.6 / 0.37 | 48.2 / 0.20 | 34.8 / 0.48 | 59.9 / 0.38 |
| before 24 Dec, c51ed0f3d | **43.3** / 0.34 | 32.6 / 0.17 | 34.9 | 39.1 | 50.6 / 0.04 | 9.0 / 0.06 | 27.7 / 0.34 | 38.8 / 0.39 | 48.3 / 0.22 | 38.8 / 0.84 | 60.7 / 0.45 |
| 24 Dec, 3891ced8c | **43.2** / 0.34 | 32.5 / 0.17 | 34.8 | 39.0 | 50.6 / 0.04 | 9.0 / 0.06 | 27.6 / 0.33 | 38.7 / 0.38 | 48.1 / 0.22 | 38.7 / 0.83 | 60.6 / 0.45 |
| HEAD 279875dd0 | **43.3** / 0.34 | 32.7 / 0.16 | 35.0 | 39.2 | 51.0 / 0.03 | 9.0 / 0.06 | 27.8 / 0.33 | 39.0 / 0.37 | 48.2 / 0.21 | 38.6 / 0.82 | 60.7 / 0.45 |

**Block search only (no NVIDIA engine, or a late pair)**

| Version | October total | Film-like, October's way | Film-like, clips equal | All, clips equal | Bosphorus | ShakeNDry | YachtRide | crowd_run | park_joy | Jockey | ReadySetGo |
|---|---|---|---|---|---|---|---|---|---|---|---|
| October, old DLL | **41.3** / 0.30 | 31.3 / 0.13 | 33.5 | 37.4 | 50.7 / 0.02 | 7.6 / 0.04 | 26.3 / 0.22 | 37.6 / 0.44 | 45.5 / 0.24 | 34.1 / 0.68 | 59.9 / 0.53 |
| October 0dcf0f30f, rebuilt | **41.3** / 0.30 | 31.3 / 0.13 | 33.5 | 37.4 | 50.7 / 0.02 | 7.6 / 0.04 | 26.3 / 0.22 | 37.6 / 0.44 | 45.5 / 0.24 | 34.1 / 0.68 | 59.9 / 0.53 |
| before 20 Dec, ad53f5eff | **41.3** / 0.30 | 31.2 / 0.13 | 33.5 | 37.3 | 50.7 / 0.02 | 7.3 / 0.04 | 26.3 / 0.22 | 37.6 / 0.44 | 45.5 / 0.24 | 34.1 / 0.68 | 59.9 / 0.53 |
| before 24 Dec, c51ed0f3d | **42.3** / 0.40 | 31.5 / 0.15 | 33.7 | 38.0 | 50.7 / 0.02 | 7.8 / 0.07 | 26.8 / 0.25 | 37.6 / 0.44 | 45.6 / 0.24 | 37.0 / 1.08 | 60.4 / 0.59 |
| 24 Dec, 3891ced8c | **42.2** / 0.39 | 31.4 / 0.15 | 33.6 | 37.9 | 50.6 / 0.02 | 7.8 / 0.07 | 26.7 / 0.25 | 37.6 / 0.43 | 45.4 / 0.24 | 36.8 / 1.04 | 60.4 / 0.58 |
| HEAD 279875dd0 | **42.3** / 0.38 | 31.6 / 0.14 | 33.8 | 38.0 | 51.0 / 0.02 | 7.8 / 0.07 | 26.8 / 0.25 | 37.8 / 0.43 | 45.4 / 0.22 | 36.5 / 1.02 | 60.5 / 0.59 |

**HEAD, one thing changed at a time**

| Row | October total | Film-like, October's way | Film-like, clips equal | All, clips equal | Bosphorus | ShakeNDry | YachtRide | crowd_run | park_joy | Jockey | ReadySetGo |
|---|---|---|---|---|---|---|---|---|---|---|---|
| As the player: Catmull-Rom warp, whole-frame motion from the engine | **42.6** / 0.35 | 31.5 / 0.17 | 33.7 | 38.2 | 49.7 / 0.03 | 6.6 / 0.07 | 27.3 / 0.34 | 37.8 / 0.43 | 47.2 / 0.23 | 38.2 / 0.84 | 60.4 / 0.46 |
| same, F83 off | **42.5** / 0.35 | 31.3 / 0.18 | 33.5 | 38.0 | 49.3 / 0.04 | 6.6 / 0.06 | 27.1 / 0.34 | 37.5 / 0.44 | 47.2 / 0.23 | 38.2 / 0.84 | 60.4 / 0.46 |
| same, reciprocal check off | **41.4** / 0.27 | 31.3 / 0.16 | 33.5 | 37.5 | 49.7 / 0.03 | 6.5 / 0.04 | 26.7 / 0.33 | 37.8 / 0.42 | 47.2 / 0.23 | 34.7 / 0.51 | 59.8 / 0.41 |
| same, look-up guard off | **42.7** / 0.35 | 31.6 / 0.18 | 33.8 | 38.3 | 49.8 / 0.03 | 6.7 / 0.07 | 27.3 / 0.34 | 37.9 / 0.43 | 47.4 / 0.24 | 38.3 / 0.85 | 60.5 / 0.46 |
| Seed like October, agreement 1.0 in the inner matcher (= F86, now withdrawn) | **42.6** / 0.30 | 32.0 / 0.15 | 34.4 | 38.6 | 50.3 / 0.03 | 8.8 / 0.03 | 26.5 / 0.31 | 38.3 / 0.37 | 48.1 / 0.18 | 37.6 / 0.73 | 60.1 / 0.41 |
| Search, agreement 1.0 (= F86) | **41.6** / 0.36 | 31.1 / 0.13 | 33.3 | 37.5 | 50.6 / 0.02 | 7.5 / 0.07 | 26.0 / 0.21 | 37.2 / 0.40 | 45.4 / 0.21 | 35.4 / 0.95 | 60.1 / 0.56 |
| Seed, setting "more" | **46.6** / 0.45 | 37.2 / 0.24 | 39.7 | 43.2 | 51.7 / 0.03 | 10.3 / 0.16 | 33.9 / 0.51 | 48.5 / 0.46 | 54.1 / 0.16 | 41.1 / 0.95 | 63.0 / 0.68 |
| Search, setting "more" | **45.4** / 0.47 | 36.3 / 0.23 | 38.9 | 42.2 | 51.7 / 0.02 | 9.1 / 0.21 | 32.4 / 0.40 | 47.9 / 0.53 | 53.2 / 0.17 | 38.1 / 1.00 | 63.0 / 0.79 |

<!-- ENGINE TABLES -->

**Where in the picture (HEAD, seed as the player runs; tiles of 32x32; kinds fixed in where.py before any engine tile was read; full table out\where_head.txt)**

| Area | Film-like: removed / damaged | Jockey + ReadySetGo: removed / damaged | RAFT there, film-like | RAFT there, Jockey + ReadySetGo |
|---|---|---|---|---|
| 5 % of tiles with most judder | 36.7 / .21 | 60.8 / .47 | 50.5 / 3.56 | 82.0 / 3.52 |
| 10 % | 36.6 / .21 | 58.0 / .61 | 48.9 / 3.49 | 78.7 / 4.70 |
| 25 % | 36.7 / .22 | 55.6 / .70 | 46.1 / 3.15 | 72.7 / 6.71 |
| Fast (48 px or more a film frame) | 34.4 / .42 | 52.7 / .59 | 48.8 / 4.53 | 63.4 / 8.09 |
| Motion edges and uncovered areas | 24.1 / .71 | 13.5 / 1.04 | 29.2 / 7.36 | 33.3 / 14.53 |
| Objects against the background | 48.1 / .11 | 48.2 / .73 | 53.8 / 1.03 | 63.3 / 3.26 |
| Flat | 26.3 / .06 | 69.7 / .43 | 27.9 / .52 | 72.5 / 2.49 |
| Textured | 32.4 / .14 | 79.4 / .47 | 39.3 / 1.50 | 82.9 / 2.80 |
| Still | 10.6 / .40 | 4.5 / 2.48 | 7.7 / 1.65 | -6.9 / 16.52 |

- 65 % of the damaged tiles are motion edges (25 % of all tiles), 61 % are fast (32 %). Largest gaps to RAFT: film-like, the tiles with most judder and the fast ones (14 points each; edges only 5); Jockey and ReadySetGo, the tiles with most judder and the edges (about 20 points each). Note: "edge" is where RAFT disagrees with itself, so RAFT's own damage there is high by definition.
- **Worst single fault, seen in the picture:** Jockey 132, left picture edge (out\look\Jockey_132_4_0_760_head.png; top: truth, A; bottom: B, engine). In a fast pan the warp reaches outside frame A and stretches its last column into a solid bar about 280 px wide. Frame B holds the true content. Such tiles are .5 % of the picture but 10 % of the damage (Jockey 2.2 % and 18 %). The same with every switch. The score leaves out the outer 64 px, so it understates this.
- **Reciprocal check** (20 Dec): the whole rise since October. On: 42.6 / .35; off: 41.4 / .27. Nearly all of it is Jockey (38.2 / .84 against 34.7 / .51): it gains where the judder is largest and pays at fast edges.
- **F83, look-up guard:** no measurable effect either way (.1 point). F101 was not run: the runner gives no grain level, so it would measure nothing.
- **F86** (withdrawn) would have cost .7 point with and without the seed, for .02 to .04 less damage.

**What the versions say**
- The engine did **not** lose against October. Up to 20 Dec it scores October's 41.9 to the decimal, so the re-graft (3 Dec) cost nothing.
- The only step is between ad53f5eff and c51ed0f3d (20 to 24 Dec): +1.4 removed, +.08 damage. At HEAD, switching off the reciprocal check takes it all back. The changes of 24 to 26 Dec add nothing measurable.
- October rebuilt with today's tool settings gives the same numbers as October's own DLL, so the shader cache and my additions do not change the score. 3891ced8c equals HEAD with F83 off in the "as the player" row, so that switch is right.
- **HEAD against October, tile by tile (seed):** 2.6 % of the tiles are better by more than 6 codes, 1.2 % worse. Fast: 4.7 against 1.7 %. Motion edges: 6.2 against 2.6 %. Jockey: 6.1 against 1.7 %. Largest losses: ReadySetGo 593 (x 3456 y 800, 411 codes; x 3520 y 576, 328), Jockey 362 (x 992 y 192, 312).
- The stretched bar at the picture edge was there in October too, by the tile numbers (7.1 % of those tiles damaged, as now); I looked only at the HEAD picture.

**Why the newer points stopped: test or player?** (HEAD = 279875dd0)

| Stop | Test or player | Proof |
|---|---|---|
| Host does not link (HEAD and the December points): LumaPlaneRow, ReadP7Slot missing | **Test project only.** The player builds the real files | Linker errors in log\build_head.txt; fixed only in my scratch worktrees (plan\link_stub.txt). Gemini's new runner had therefore never run. Gemini must fix its project |
| "published no pair for frame 2" (HEAD) and the empty "motion score:" (3891ced8c) | **Test helper**, by code and by run. Player: see below | Since the December rewrite the producer has two stages. MotionAheadProducer.cpp line 1788 counts the frame when the card has been asked; the pair is published later by the second stage. ProducerPairs.h (Push) sees the count, asks once and gives up. ProducerPipelineIdentity passes because it asks again until the pair is there. With the same waiting in the helper the pairs arrive. The empty text was my own mistake: the message was put together before the call had filled it |
| Code 40 becomes 64 (HEAD), 40 stays 40 at 3891ced8c | **Test**, by code and by run: the unchanged check with the switch set as the player sets it gives 40/40/40 and 980/980/980 (out\head\footroom.txt) | The libplacebo file changed on 24 Dec (b61b9a3b1): keeping BTB/WTW is now a switch, off by default. The player switches it on before every frame on the VP-V path (CoreSegments.inl 1037; preserveExtendedRange is on by default, no viewer setting). The bare check never sets it |

**Bypassed by me, only in my scratch hosts:** the output checks that run before the score. The failing footroom check is NOT hidden: it is run on its own, once as it stands (fails) and once with the switch set as the player sets it.

**Player, late pair:** if the pair is not there when the frame is shown, the matcher runs its own block search and reports it (VectorEngineEstimateHost.cpp 590, 616). The picture does not fail; it gets the "search" quality instead of the "seed" quality. Before that it asks once more within the frame's time budget (OnDemandFill). One miss is only counted; a lasting run of misses becomes a visible fallback. In my runs about 9 of 10 pairs were published only after their frame had been counted (loaded laptop), so the old helper had to fail. Older test logs of the real renderer show 3 to 8 missed pairs at start-up, then nearly all taken (65 taken / 5 missed, 82 / 5; worst 114 / 25). Not measured at HEAD in a real playback.

## C. Proof: PASSED
RAFT, seven clips, 42 places, 132 real in-between pictures. Same weights, 1920x1080, 12 updates, half precision (October's first run; its full-precision run differs by at most .2). Nothing was adjusted.

| Judder removed, % | All | Film-like | Other (Jockey, ReadySetGo) |
|---|---|---|---|
| A only, October | 50.4 to 50.5 | 36.4 | 60.6 to 60.7 |
| **A only, now** | **50.45** | **36.42** | **60.72** |
| Blend, October | 55.8 | 46.5 | 62.6 to 62.7 |
| **Blend, now** | **55.81** | **46.46** | **62.65** |

Every clip also matches October's table to .1, for A only, the blend and "best of A and B". So the tool may be used.

**New, not measured in October:** RAFT damages 4.06 % of the tiles (film-like 2.07 %), the blend 4.10 %. The engine's October figure was .30 to .40 %. RAFT is not a target for damage: part of its lead in judder removed is bought with places the engine refuses to move.

## A. The definition
**Certain** (from October's own code: the RAFT script restored from the session log, RunBetaRealFootage in the repository, and the grouping script):
- Pairs: UVG frames n and n+5 (24p), truth n+1 to n+4. Xiph n and n+2 (25p), truth n+1.
- Six places per clip from 3 x spacing + 2 to frames - spacing - 2; three warm-up pairs for the engine.
- Full 4K luma in 10-bit codes, every second pixel, 64 px margin, mean absolute difference.
- Removed = 1 - summed error / summed error of A unchanged. Clips with much motion weigh most, and a UVG clip counts four times a Xiph clip.
- Film-like: Bosphorus, ShakeNDry, YachtRide, crowd_run, park_joy. Other: Jockey, ReadySetGo.
- Damage: share of 32x32 tiles more than 6 codes worse than A unchanged, mean over pictures.
- "Damaged .30 to .40" and 41.3 to 41.9 were scored with D2, D4 and the roll-off off.

**Inferred:** the old host DLL in C:\dev\videoprocessor (17 Oct 05:57) is close to 0dcf0f30f. Its text contains the seed set and the landing check and no Catmull-Rom warp; its exact commit is not recorded.
**Difference that remains:** the engine test scales the 8-bit clips by 4, the RAFT script by 1023/255 (.3 %). Kept as it was.
**Unknown:** nothing that affects the score.

The scoring part of the test at HEAD is the same as in October (compared line by line; only messages and one extra table differ).

## TD half: trusted vectors against RAFT
Counting rules were written before any vector was scored (TD-RULES.md):
- Trusted blocks only: within .25 and .5 px; more than 1 and 3 px off; share of the picture trusted.
- Film and native rate, 4K and 1080p, flat / textured / motion edges apart.
- Blocks where RAFT disagrees with itself are UNKNOWN. "Wrong" needs RAFT to be far off AND to predict the master better. Both numbers are shown.
- Prediction along the vector against a wrong place 64, 40 px away.
- Check passed: RAFT's own vectors score 100 %, the same moved by 2 px score 0 %.
- RAFT fields: film and native rate complete (168 files).
- The camera study's RAFT fields could not be shared: other clips, 8-bit input, 16 updates.

## Kept for later
- **Vectors and trust, all versions:** out\<version>\npz (film and native rate, 4K and 1080p; head 1848 files, oct 672, bad53, bc51, b3891 1008 each). RAFT fields for all pairs in fields\.
- **Pictures for the owner's motion clips:** out\head\seq: Jockey, ReadySetGo, Bosphorus, YachtRide from frame 132, 24 film pairs, 96 in-between pictures each, "as the player" row; 16-bit 4:2:0, 3840x2160 (.p016), 9.6 GB. October's engine, same frames: out\oct\seq.
- **Tile errors of every picture:** out\<version>\tiles; tables with where.py, versus.py, edgeband.py.
- **Scratch worktrees** (nothing committed): D:\codex\videoprocessor\ms-head, ms-b3891, ms-bc51, ms-bad53, ms-oct, ms-player. Their changes: plan\final_*.patch. ms-player holds both experiments.
- The provisional score from the processor mirror is dropped: the real engine has been scored.
- Shader cache switched on in the scoring hosts (compile time only; October's numbers unchanged by it). Times are not reported: the machine was loaded.
