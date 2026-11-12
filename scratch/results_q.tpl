
## Quality (still frames, 3 masters x frames 12,35 = 6 pictures, 1080p -> 3840x2160, real renderer)

Truth = D:/codex/upscale-study/seg/{boat,chimera,foodmarket}_s0.mkv (4096x2160 fill-cropped to 3840x2160), ideal 1080p downscale, upscaled by each arm.
Means over the 6 pictures per zone (psnr_Y / ssim_Y / lpips; lpips lower is better):

```
@@MEANS@@
```

A/A (ctrl_ewa vs aa_ewa, separate runs): zone means identical to 4+ decimals (edge |delta| psnr 6e-6, ssim 1e-8, lpips 2e-7).
Note: h5a (5a blend with a sharp base shape) is nearly the same picture as plain c_l4s (edge psnr_Y 41.47 vs 41.43).

### Verdict-rule table (best CNN vs best classical incl. arm 5; paired bootstrap 95% over the 6 pictures, 10000 resamples)

```
@@VERDICT@@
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
