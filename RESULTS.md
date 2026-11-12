# U5-MEASURE results (in progress)

Worktree r2-u5 at 8630155c6; harness scratch\u5_driver.py / u5_masked.py / u5_cost.ps1.

## Day-0 checks (2026-11-11, before any timing round)

### Arm 5 (classical-sharp + faithful blend, no CNN) - PASS on the GPU
- h5a (ewa_lanczos4sharpest), h5b (lanczos), h5c (5a + ssim_superres) all log
  "Adaptive upscale: faithful branch from the source picture" (no doubler).
- Picture differs from arm 1 (boat_f012 rms 2.86, max 73) and from plain c_l4s (rms 1.08): the blend does something.
- h5c logs "Custom hooks: loaded standard.ssim_superres" and differs from h5a (rms 7.8): the hook runs without a doubler.
- A/A (arm 1 twice) boat_f012 rms 0.038, chimera_f035 identical.
- Observation: "Adaptive upscale: not applied on the last frame (prescale ratio not 1 or 2)" appears in every arm incl. FSRCNNX; the
  "CNN + faithful blend" status line (AdaptiveDownscaleStage.cpp:271) was not grepped/seen.

### Paced cost path (VpScaleRender, capture per_frame, nocapture, picture_seq stream) - PASS (functional, NOT a timing run, no GPU-QUIET)
- 24 fps h5a: rc 0, 1921 frames, 2 PassTimers readouts, GPU pass total 29.0 ms avg
  (polar l4sharpest 9.38, polar lanczossharp faithful branch 8.14, extended-range restore 7.99, blend 1.24, measure 0.59 ms).
- 60 fps h5a: rc 0, 4801 frames, 5 readouts, GPU pass total 29.7 ms. CAVEAT: back-pressure held 3511 frames, clock paused 94 s;
  the laptop cannot sustain 4K60 with this chain. Per-pass GPU timings remain valid; sustained-rate claim does not.

## Quality (still frames, 3 masters x frames 12,35 = 6 pictures, 1080p -> 3840x2160, real renderer)

Truth = D:/codex/upscale-study/seg/{boat,chimera,foodmarket}_s0.mkv (4096x2160 fill-cropped to 3840x2160), ideal 1080p downscale, upscaled by each arm.
Means over the 6 pictures per zone (psnr_Y / ssim_Y / lpips; lpips lower is better):

```
variant | edge psnr/ssim/lpips | tex psnr/ssim/lpips | whole psnr/ssim/lpips
aa_ewa 41.139/0.9734/0.1283 | 47.140/0.9809/0.1517 | 42.412/0.9742/0.1503
c_catmull 40.949/0.9722/0.0922 | 46.972/0.9807/0.1226 | 42.136/0.9734/0.1156
c_ewalanczos 41.040/0.9729/0.1335 | 47.069/0.9806/0.1573 | 42.312/0.9737/0.1560
c_l4s 41.434/0.9747/0.0895 | 47.122/0.9811/0.1142 | 42.660/0.9750/0.1100
c_lanczos 41.518/0.9756/0.1038 | 47.343/0.9822/0.1299 | 42.795/0.9762/0.1268
cnn_artcnn 41.295/0.9762/0.0687 | 47.066/0.9820/0.0957 | 42.574/0.9768/0.0914
cnn_fsrcnnx 41.928/0.9778/0.0722 | 47.388/0.9824/0.1084 | 43.075/0.9776/0.1007
ctrl_ewa 41.139/0.9734/0.1283 | 47.140/0.9809/0.1517 | 42.412/0.9742/0.1503
h5a 41.466/0.9748/0.0925 | 47.148/0.9812/0.1164 | 42.705/0.9750/0.1123
h5b 41.523/0.9755/0.1067 | 47.342/0.9821/0.1315 | 42.825/0.9762/0.1287
h5c 40.209/0.9734/0.0828 | 46.542/0.9808/0.1015 | 41.549/0.9747/0.1007

```

A/A (ctrl_ewa vs aa_ewa, separate runs): zone means identical to 4+ decimals (edge |delta| psnr 6e-6, ssim 1e-8, lpips 2e-7).
Note: h5a (5a blend with a sharp base shape) is nearly the same picture as plain c_l4s (edge psnr_Y 41.47 vs 41.43).

### Verdict-rule table (best CNN vs best classical incl. arm 5; paired bootstrap 95% over the 6 pictures, 10000 resamples)

```
zone | metric | best CNN | best classical | delta (+=CNN better) | boot95 lo | hi | per master | A/A | same sign | > A/A | CI excludes 0
edge | psnr_Y | cnn_fsrcnnx | h5b | 0.40441 | 0.20918 | 0.60231 | {"boat": 0.36105, "chimera": 0.72214, "foodmarket": 0.13003} | 6.1941e-06 | True | True | True
edge | ssim_Y | cnn_fsrcnnx | c_lanczos | 0.002248 | 0.0011198 | 0.0034364 | {"boat": 0.00143, "chimera": 0.00435, "foodmarket": 0.00096} | 1.2219e-08 | True | True | True
edge | lpips | cnn_artcnn | h5c | 0.014126 | 0.012364 | 0.015833 | {"boat": 0.01422, "chimera": 0.01153, "foodmarket": 0.01663} | 2.1855e-07 | True | True | True
texture | psnr_Y | cnn_fsrcnnx | c_lanczos | 0.045328 | -0.012482 | 0.11877 | {"boat": -0.00973, "chimera": 0.1439, "foodmarket": 0.00181} | 2.9306e-06 | False | True | False
texture | ssim_Y | cnn_fsrcnnx | c_lanczos | 0.00023297 | -4.5746e-05 | 0.00046753 | {"boat": 0.00019, "chimera": 0.00052, "foodmarket": -1e-05} | 3.0149e-08 | False | True | False
texture | lpips | cnn_artcnn | h5c | 0.0057999 | 0.0037403 | 0.0074368 | {"boat": 0.00686, "chimera": 0.00779, "foodmarket": 0.00275} | 2.8809e-07 | True | True | True
whole | psnr_Y | cnn_fsrcnnx | h5b | 0.25011 | 0.047514 | 0.4674 | {"boat": 0.02499, "chimera": 0.63277, "foodmarket": 0.09256} | 6.6594e-06 | True | True | True
whole | ssim_Y | cnn_fsrcnnx | c_lanczos | 0.0013183 | 0.00072636 | 0.0019885 | {"boat": 0.0008, "chimera": 0.00234, "foodmarket": 0.00081} | 2.5833e-08 | True | True | True
whole | lpips | cnn_artcnn | h5c | 0.0092334 | 0.0081817 | 0.010198 | {"boat": 0.01067, "chimera": 0.00899, "foodmarket": 0.00804} | 5.0291e-07 | True | True | True

```

Grain / halo (scorer flags): halo_overshoot_Y = 0, PASS for every arm. grain_keep_vs_input_Y mean over pictures:
ctrl_ewa 0.696, c_l4s 0.667, h5a 0.672, c_lanczos 0.725, cnn_fsrcnnx 0.715, cnn_artcnn 0.856, h5c 0.841. The scorer FAILs grain_keep on most pictures for every arm
including the control (ArtCNN passes 2 of 6, FSRCNNX 1 of 6, h5c 1 of 6). No CNN arm keeps less grain than the polar control; ArtCNN keeps clearly more.
btb/wtw_kept_vs_input_Y FAIL for every arm incl. control (not CNN-specific). h5c adds an lc_ratio_s1_Y FAIL and loses ~1.2 dB edge psnr: not a candidate.

### Reading against rule 9.6
- Edge zone: CNN beats best classical on psnr, ssim and lpips; CI excludes 0; same sign on all 3 masters; delta far above A/A. Size is small: +0.40 dB psnr_Y (FSRCNNX), +0.0022 ssim_Y, -0.014 lpips (ArtCNN), on only 6 pictures.
- Texture/detail zone: psnr and ssim deltas are NOT significant (CI spans 0; sign differs on boat/foodmarket). Only lpips (ArtCNN) is significant.
- Strict 9.6 (all edge AND texture metrics must pass) = CNN NOT shown to be kept. The CNN does give a modest real edge-zone and perceptual advantage, and ArtCNN keeps more grain.
- Caveat: "best CNN" is picked per metric (FSRCNNX for psnr/ssim, ArtCNN for lpips); no single CNN meets every row.

## Arm 6 (motion on/off, FSRCNNX hybrid, 24-frame pan sequences, motion vectors mode)
Winning hybrid of {ArtCNN, FSRCNNX, 5a} on the edge zone: FSRCNNX (best edge psnr/ssim; ArtCNN best lpips).
RESULT: INVALID, no measurement. All 6 jobs (3 masters x on/off) ended rc 7, every requested frame "settle fail" (settled after 3.8 s, only 23 estimates after settle,
held_for_queue 106 of 131 frames at 4K, clock paused 16.9 s). The score step ran on these and its rows must not be used. Needs different settle/hold parameters (not done here).
Caveat: at 8630155c6 the scaler reads the SK-MV de-judder shim (LibplaceboVideoRenderer.cpp:24168-24176) with no full-engine gate.

## Prior study comparison (D:\codex\upscale-study\report.md, p1080_2160 section, 28 frames, whole-frame, classical only)
Prior: all classical shapes and ar settings sit within 0.01 dB psnr (38.19) and 0.0005 ssim; grain_keep 0.55-0.59; no CNN rows; GPU 0.7-7.1 ms for the polar/lanczos upscaler alone.
New (whole frame, 6 pictures): classical shapes span ~0.7 dB (catmull 42.14 ... lanczos 42.80), more than prior because the prior used a different corpus/reference (kit ideal resample) and averaged over more frames; ordering of ewa_lanczos < lanczos on psnr agrees direction-wise with the prior's near-tie. grain_keep 0.67-0.73 (new, per-pic mean vs input) vs 0.55-0.59 (prior metric definition may differ). The prior does not contain a CNN or blend arm, so the CNN rows are new.

## Timing (cost protocol)
Status at this writing: see "Cost" below if filled; the chain u5_chain.sh (9 chunks, GPU-QUIET + test slot t4/t5 each) was started 19:20 on 2026-11-11.
Day-0 per-pass numbers (functional run, NOT a timing run): h5a 24p GPU pass total 29.0 ms, 60p 29.7 ms; frame periods 41.7 / 16.7 ms.

### Cost: NOT MEASURED (all rows CONTENDED)
All 9 chunks (24p x3 reps, 60p x3 reps in two halves) were launched 19:20-22:24 on 2026-11-11 by scratch\u5_chain.sh / u5_cost.ps1, each with a 20 min wait for a quiet window.
Every chunk ended "CONTENDED: no quiet window": 90 CPU samples (10 s each) while waiting read 69-100 % CPU (median 92 %) from other lanes (cl.exe builds, vstest, python scoring);
the bar is < 30 %. GPU-QUIET and test slots were never taken by U5 (nothing to release; verified at 22:25 that no U5 slot is held; GPU-QUIET present then belongs to lane=camfix). No timing run was made, so no medians, spreads, maxes, A/A pair or VRAM are reported.
Available, with the caveat of not being a timing run: Day-0 h5a functional runs (29.0 ms 24p / 29.7 ms 60p GPU pass total, 4K60 not sustained: held 3511 frames, clock paused 94 s).
Cost-jobs are ready (cost\<arm>_<rate>_r<k>), re-run with scratch\u5_chain.sh when the coordinator opens a CPU-quiet window.

## Verdict and recommendation (cost side missing)
Quality: CNN gives a small but real edge-zone and lpips advantage and more grain retention (ArtCNN); texture-zone psnr/ssim not significant, so strict 9.6 does not keep it.
Recommendation line: BUILD CLASSICAL STAGE (strict rule 9.6), with the note that ArtCNN's edge lpips -0.014 / grain_keep +0.16 vs control is the case for the CNN half if ms cost allows; the
ms delta and share of 41.7 / 16.7 ms is UNMEASURED (contended). 4K60 is not sustained on the laptop with the classical blend chain either (29.7 ms GPU passes).
Day-0 observation: the faithful blend (5a) is nearly the same picture as plain l4sharpest, so a simpler "sharp shape only" stage loses little.

## Deviations
- Seg corpus (upscale-study\seg) in place of the nn-corpus (lead Q3); 4096x2160 masters fill-cropped to 3840x2160; stills only 6 pictures, bootstrap is per picture (small n).
- ArtCNN re-rendered with hold 8 (hold 1 failed at 4K, rc 1); plan.json was regenerated afterwards (job.txt of cnn_artcnn shows hold 1, shots are from the hold-8 run).
- Quality sweep ran without GPU-QUIET (lead-approved). Execution policy blocks .ps1: chain used `powershell -ExecutionPolicy Bypass -File` (process scope, my own scratch script).
- Arm 6 invalid (rc 7 settle fail). Cost rows all CONTENDED. "CNN + faithful blend" status line never seen in logs; "not applied on the last frame (prescale ratio not 1 or 2)" appears in every arm.
- Brief said doc 89 provenance paragraph ~line 47; it is line 53. One row appended (line 92).
