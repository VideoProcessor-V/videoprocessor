# Order: depth first (step 1 of the pipeline), 2026-12-31 10:13 (change log 54)
**One file for everything on this subject.** Change log 52 stays valid as STAGE 1 below; change log 53 is taken up in here (its TD part waits). Reasons and laws: DEJUDDER-DESIGN.md, points 8 to 28 (`D:\codex\vp-handover\td-plan-2026-12\core\`).
**Owner's decisions behind it:** focus / front / back is STEP 1 of the pipeline, "a fundamental core truth"; causes before rules; as close to physics as we can; no arbitrary numbers (every fixed value: source in the picture or a written reason); cost does not depend on the number of things.
**Where:** `dj-base-wire`, processor only. New code in one file `stations/step1_depth.py`; switch `depth_first`, default off, off = bit-equal to today. Writer of the code is not the writer of the tests. Hand over after EVERY stage; do not begin the next one before our answer. If usage runs short: finish the stage, note where you stopped.

## Stage 1 = change log 52 (you are on it)
Edge rule in one pass, per-point output, dispute map, total blur as an extra column. Please make sure the per-point list holds: position, normal, blur width of BOTH sides with spread, width of the outline itself, vote, confidence, reason for silence.

## Stage 2: step 1 as a module of its own, from ONE film frame, before any motion
1. **True edge:** rough edges from the picture itself (not from the motion map); at each point search the strongest gradient along the normal, place to part of a pixel. (Our trial, search +-8 half px: right answers 69 to 93 % instead of 30 to 99 % depending on where the line happened to lie.)
2. **Step in depth, without a side:** |width left - width right| against their own spread. SUDDEN = within the width of the blur itself, against the course on both sides. GRADUAL = no step: a thing may reach through the focal plane (arm towards the camera). Never one mean width per piece.
3. **Side:** the outline is as sharp as the thing in front, whatever the blur comes from (lens or pan).
4. **Silence** is a normal answer: all sharp, drawn picture, no structure. No step in focus does NOT mean same depth.
**Tests:** sharp before soft, soft before sharp, smeared by motion before still, still before smeared; slanted bar through the focal plane (one piece), the same bar crossing itself (step only at the crossing); all sharp (silent); each at three grain strengths. Table: right / wrong / silent per case. Real pictures: O16 frames 4 and 5, Jockey_247 frames 0 and 1 (sleeve / white post), as a sheet: steps drawn as lines, colour = side in front. No decision for the drawing yet.

## Stage 3: third witness, "the outline moves with the thing in front"
At the same points: does the edge patch (gradients) reappear in the neighbour frame with the motion of side A or of side B? Silent if both move alike. Our trial to reproduce: `audit-C\third3.py`, made fence, true motion: free outline 69 to 73 % right, at the bars (thing BEHIND) 72 to 79 %, plain figure 90 to 93 %, majority right in every case.

## Stage 4: sort, per stretch of edge, THEN form things
1. A step in focus OR a step in motion triggers; the three witnesses (covering over time, sharpness of the outline, motion of the outline) answer per stretch.
2. Agree = order; one answers = order with less confidence; two against each other = dispute list, no cut from it. A decided motion order CAN be put in dispute (white post: .97 and wrong).
3. Things: an outline belongs to the side in front; a piece with a sudden step inside is split there; gradual stays one. Sum per stretch, a thing may be in front at one stretch and behind at another (fence).
4. Hidden in both neighbour frames and "behind" = takes the camera's motion (or that of its layer), no search result.
**Must become right:** Jockey_247 pair 0 .8, pairs 1 and 2 .4 (white post dragged by the sleeve; damage today 1.19, 1.59, 2.18). **Must stay as good:** O16 with today's edge rule, B20, B21, O15, O10.

## Later, NOT in this order
Edges given to the motion search; one focal plane over the whole frame; change of focus over time; soft edge from the measured width; TD curve, gate and reach. Each comes only after stage 4 is shown in pictures.

## Out of the base after looking at the pictures (do not repair)
`bg_frame_agreement` (film-frame check), `opt3_water_alone`, `opt6f_fold_rule` as built, `bend_smooth`. `opt6n_borrow` as built (no effect, 5 to 13 min per picture). Not run any more: `opt6b_piece_checks`, `opt4_unsure_no_vote`.

## Added to stage 2 (owner): cuts and still scenes
- Step 1 needs ONE frame and no motion; it must give its answer on a still picture as well. Anything kept from earlier frames is a starting value, never a vote, and is cleared at every cut and at an unknown cut verdict. The verdict is an INPUT (`cut_before: bool or None`), no detector of its own.
- Tests: still scene (same steps in every frame); cut between two shots (first frame after it = same answer as alone); dissolve (silent); fade to black (silent below the grain limit, never "blurred").

## Added (owner), for stages 2 and 4: edges propose, steps confirm; stable order
- **Stage 2:** edges of the picture PROPOSE a separation; a proposal is marked confirmed only by a sudden step in blur between its sides. Test: striped shirt and shadow edge (proposed, NOT confirmed); sleeve before a smeared post (confirmed). Report: proposed / confirmed / open.
- **Stage 4:** an open proposal is also confirmed by different motion of the two sides. No confirmation = one thing. Pieces glued by a wrong match come apart at confirmed edges.
- **Stage 4, stability:** an order may change only if the widths of the two sides approach and pass each other, or on clear evidence of all witnesses that answer; a flip without that keeps the old answer and goes to the dispute list. Cleared at every cut. Test: made picture with a thing swaying through the focal plane (order constant), one thing really stepping in front of another (order changes within the frames where the widths meet), B21 frames 2 and 3.
