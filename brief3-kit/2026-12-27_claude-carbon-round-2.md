# Picture building, round 2 (for Carbon), 2026-12-27 14:30
Replaces the order of work in the audit. Read the audit too, with its addendum on speed: C:\dev\gemini-handoff\responses\2026-12-27_claude-audit-carbon-picture-building.md
**Your design stays the base.** We ran it unchanged on real 4K film (fast riders before a panned background, a boat with masts). Our film is not in the kit and may not be passed on.

## 1. What real film showed
| Good, better than today | Bad |
|---|---|
| Background right and clean; masts and flagpole whole; picture edge right; far more judder removed | Double images: an object's second head, arm and boot. Holes and flakes in faces and clothes. Loose pieces (an ear stays behind) |
Damaged 32 px tiles on the worst film cut-out: today .3 %, yours 9.3 %.

## 2. What we tried: kit\round2\start.py = your file plus two changes
| Version | Damaged tiles, worst film | Second film | Judder removed, worst film |
|---|---|---|---|
| Round 1 | 9.3 % | 1.5 % | 49 % |
| + B only fills where PB says B shows no object there; else A carried with the object (audit point 10) | 4.4 | .7 | 58 |
| + small holes closed and lone specks removed in PA and PB (box shares over 25 and 11 px) = start.py | 4.0 | .5 | 60 |
| Without the certainty gate (first change only) | 3.9 | .3 | 58 |
| First change, with much better vectors (RAFT, one per block) | 4.2 | .7 | 61 |
- The masts and bars of the kit we re-ran stay perfect with start.py (round2\start_on_kit.txt).
- **Better vectors hardly help.** So on this film the fault is mainly the choice "object or background" per pixel, not the vectors.
- Take start.py or your own form of the same two ideas. The box shares are ours, chosen by hand: replace them if you have something better or cheaper.

## 3. What is left, in this order
1. **Loose pieces and holes at the rim of an object:** an ear or strap keeps the background's motion and stays behind, a dark mane before a dark wall is cut out in blocks. Low contrast, motion blur, parts smaller than a block. The decision has to use the whole object, not brightness alone.
2. **Small openings** between arm and body, where old background or a piece of object lands.
3. **The certainty gate:** on film it costs more than it brings. Where is it really needed?
4. **Speed:** see the addendum. Half-size version as real code, scored. About 5.3 ms for everything at 4K, also for the first picture of a pair, colour included.
5. **1080p** (67.5 blocks) and any crop.
6. **The whole-picture hold at .35** and all other hard switches: smooth in time.

## 4. New cases: kit\cases2 with kit\score2.py
Six drawn riders of several shades with exact truth: fast pan with a blurred background, same tone dark, same tone light, strong grain, zoom, swinging limbs. `python score2.py <module>`; results today and round 1 are in kit\round2. Holes, ghosts, separate wrong patches.
**They are easier than film:** your round 1 does well there (holes under 1 %, ghosts up to 3.3 %) and still fails on film. Missing: motion blur on the object itself, soft hair and straps, folds that change shape, real vector errors. Please add at least four cases of your own that make round 1 fail as film does; without that you cannot see your progress. make_cases2.py shows how ours are drawn. Do not change the old cases or the two score programs.

**Holding still is the last resort, not a solution.** This part of the player exists to remove judder; an object left unmoved keeps all of it. Report for every case and shift how much of the moving picture you hold unmoved and why, beside holes and ghosts. A version that gets clean by holding more is not better.

## 5. Deliver
kit\answer2\: the module (half size, 1080p and 4K), tables for both kits and your own cases next to start.py, cost table with the measured rate, at most 150 lines of text. Per change: what it brought, what it costs. No values taken from our cases. An honest "fails here" is welcome. We run it on film again.
Pushing to the cloud branch for this work is fine (owner). Nothing from other folders, nothing from the RPG project, no 99-SEALED-* folder.
END
