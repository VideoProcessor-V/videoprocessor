# Picture building, round 4 (for Carbon): moving cloth and thin fast things, 2026-12-28
**One self-contained problem that nobody else works on: draw an in-between picture of CLOTH IN MOTION (folds, motion blur, contradicting vectors) and of THIN FAST THINGS (whip, straps, ropes, narrow legs) that neither flecks, nor blurs, nor loses parts.** Background behind people and the search itself are being worked on elsewhere: leave them alone.

## 1. Where we stand (your rounds 1 to 3 helped; this is our own line since then)
Code for reading, does not run without our film tools: kit\round4\reading (field.py = refined vectors and "seen in the other frame"; draw2.py = drawing; draw4.py = repairs; pair.py = products from the pairs before and after).
How it works: vectors refined 32 -> 16 -> 8 px, both directions; every half-size pixel gets one motion, checked against the neighbouring frames; order front / behind; then the pixels of ONE frame in whole steps, so it is as sharp as the film. People, faces, letters, rails, boat: good.

## 2. What fails on real film (the film stays with us)
| Tried in moving cloth | Result |
|---|---|
| One motion per pixel, one frame's pixels | hard dark flecks in the folds; about 65 % of the blocks count as "hidden", neighbouring vectors contradict each other |
| One calm motion for the area, both frames mixed | flecks gone, but blur; where the area's motion was the background's, a narrow LEG and an EAR vanished |
| The same only at false seams (motions many pixels apart, a step neither frame has), detail from one frame | best so far: most flecks gone, sharpness kept; dark smudges and a ragged edge at a fold remain, a fast sleeve still tears |
| MIXING THE VECTORS (mean of nearby vectors of the same thing, weight 1 / max(1, own error), one frame's pixels; idea from Dense Inverse Search) | folds sharper, but new hard specks and jagged lines at outlines. Suspected, not proven: the choice between A and B is still a hard switch, and vectors are mixed across outlines |
| Not tried | mixing only INSIDE one thing with the frame chosen once per patch; a smooth patch deformation (affine or finer) per piece of cloth |
Thin things: the whip is lost, straps are bitten off. Suspect: the vector median, and a block search in which the background always wins.

## 3. Order of work
1. **Build drawn cases that fail like the film** (our old cases do not): kit\cases4, with exact in-between truth and true motion.
   a) cloth: folds that slide, turn and change brightness, weak texture, film grain, motion blur of a 180 degree shutter, 10 to 80 px per film frame at 4K; one case with a person's arm crossing it;
   b) thin: a whip 4 to 8 px wide that swings and bends, straps, a narrow leg before a hedge moving 200 to 500 px the other way;
   c) both on top of a clean, simple scene, to show that nothing gets worse there.
   Vectors with the errors of a real matcher (8 px blocks, wrong in clusters, pulled towards the background at rims), and a second set with perfect vectors. Show first that methods 1, 2 and 4 of the table fail on them as described. If a case does not fail, say so.
2. **Is it the motion or the drawing?** With perfect vectors: does the drawing still fail? This decides where to work.
3. **Solve it.** Judge by looking at full size beside the truth, numbers only confirm. Report the WORST place of every picture, not only averages; share of 32 px tiles under 70 % of the true fine detail; parts missing (yes / no, by thing).
4. **Cost** for a small laptop card: reads per pixel and number of passes. Aim under 1 ms at 4K, only in the places concerned.

## 4. Conditions
- Sharp is the normal case, soft the justified exception. Still and slow things are never softened. Fine detail and grain from one frame, never averaged. A missing part is a fail whatever the score.
- No neural nets. Do not build methods from patents listed as active (US8411751, US10057596, US8976258, US8311116).
- No values fitted to the cases; keep two cases of each kind aside, unseen until the end, and report them separately.
- "This cannot be solved from two frames, because ..." with proof is a welcome answer. The frame before and the frame after may be used.

## 5. Deliver
kit\answer4\: one module (numpy), cases4 with their generator, score4.py, before / after pictures at full size, and at most 120 lines of text, worst first: what fails still, what helped, what did not, cost. Do not change old cases or score programs. Nothing from other folders or the RPG project.
END
