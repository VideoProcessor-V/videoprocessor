# Stage 2 (`stations/step1_depth.py`) Raw CPU Test Run Status

All tests were executed strictly on CPU (`CUDA_VISIBLE_DEVICES=-1`).

## File Integrity (SHA-256)
- `stations/step1_depth.py`: `ca78f667e0484c1a6e2129cffa7118da71ba5928875319b60c314fbe907a3e14`
- `tests/test_step1_depth_cpu.py`: `75f3418a9e0605e620d5fbbc13c87cf12771c35ab0b0a06affedfec7d307b0a1`
- `stations/blur_width.py` (FROZEN Stage 1): `d996b69d81d52eb82e64ff8ec625f8413055bf32596e5bdd850b19e15a6173de`
- `stations/focus_edge_switches.py` (FROZEN Stage 1): `a93d0c99455f6175f19b74280f0820b8a9aef5b7da2bbfdcb500689515c9b66e`
- `ops.py` (FROZEN): `450edcc4aa24fd5b38b9355da5b4d2996631e3ef5ba1fcb3b5944ea6873004d5`
- `cache.py`: `e1f12f0c27c5a23eaf6b76d0e56cfcdd06cdb7830c04076e688ed5e8dd3e8562`
- `settings.json`: `a6a0f6d3c2f31e80aeae5c7a38bebe029099af28047ec9cc8b2c22fa7b1e7dde`
- `stations/pipeline.py`: `99b2c662512960cc8f960033184363fe60ba888d9aeb94aeac413789047c91f5`

## Regression Suites (Stage 1 — Frozen)
- `tests/test_one_pass_edges_cpu.py`: **8 / 8 PASS** (256.80 s)
- `tests/test_focus_face_wire_cpu.py`: **12 / 12 PASS** (593.25 s)

## Stage 2 Suite (`tests/test_step1_depth_cpu.py` — 13 tests)
Result: **10 PASS / 3 FAIL**

| Test | Status | Raw Measured Output |
|---|---|---|
| `test_1_seven_synthetic_cases_three_grains` | PASS | All 21/21 cases passed. Case 1: `+492/-0`, `+443/-4`, `+523/-13`. Case 2: `+230/-2`, `+249/-3`, `+313/-2`. Case 3: `+90/-4`, `+80/-4`, `+99/-4` (`h_sud=0`). Case 4: `+225/-0`, `+227/-0`, `+222/-0` (`h_sud=0`). Case 5: `32/41/46` vs naive `1257..1270`. Case 6: `+126/-4` (96.9%), `+123/-5` (96.1%), `+128/-6` (95.5%), `out20 = 102/7279, 122/7333, 14/5847`. Case 7: `0, 0, 0`. |
| `test_1b_auto_grain_estimation_no_oracle` | PASS | `g=0.5`: `+461/-0`, `+225/-3`, `0`. `g=2.0`: `+502/-6`, `+296/-3`, `0`. `g=5.0`: `+524/-8`, `+321/-2`, `0`. |
| `test_1c_four_axis_motion_smear` | PASS | All 8/8 cases 0 wrong, 0 parallel false steps: `+0` `+114/-0`/`+210/-0`, `+90` `+89/-0`/`+207/-0`, `+45` `+80/-0`/`+241/-0`, `-45` `+93/-0`/`+207/-0`. |
| `test_2_true_edge_subpixel_localization_and_neg_control` | **FAIL** | `med_err = 0.100 px`, `wrong = 0`, `native vert = 0.090 px`, `native diag = 0.128 px`, **`right = 63/80`** (assertion requires `> 64/80`). |
| `test_3_still_scene_cuts_dissolve_and_fade_to_black` | PASS | `still multi-grain sudden = [413, 355, 394]` (spread `58 <= 67`), `right_rates = [0.992, 1.0, 0.995]`, dissolve `bnd_dec=3 vs 380`, fade & dark 10-bit `FADE_BELOW_GRAIN`, ramp `0` edges. |
| `test_4_depth_first_switch_and_pipeline_bit_exact` | PASS | `O/C/fr/idx` 0.0 ULP bit-exact (`False`, `True`, cached `True` vs `L12`, `mem_hits=7`), `sudden=41`. |
| `test_5_cost_invariance_and_bit_exact_repeatability` | PASS | `1 obj=493.47 ms`, `10 obj=449.53 ms`, `50 obj=274.42 ms` (ratio `0.56x`), bit-exact repeat. |
| `test_6_real_frames_jockey247_and_o16` | **FAIL** | `Jockey_247 f0: total_sudden=1396`, `patch[2130..2220, 740..850] = 0 (+0/-0)` (assertion requires non-zero detections in the jockey/horse border patch). |
| `test_7_order_certainty_and_temporal_dispute` | PASS | Sparse traps silent (`prob_right <= 0.026`), `O16` strong `0.9988`, `90` stretches verified. |
| `test_8_edges_propose_steps_confirm` | PASS | `striped_shirt=0`, `shadow_edge=0`, `sleeve_before_post=+189/-0` (100.0%). |
| `test_9_measure_stretch_steadiness_synthetic` | PASS | All synthetic stretch steadiness checks passed. |
| `test_10_perturbations_edge_regimes_and_api_smoke` | **FAIL** | `10a`: `fine_tex2d(p=16)=268`, `fine_str1d(p=16)=+66/-0`, `fine_tex2d(p=24)=+406/-40`. `10b`: `razor_sharp(0.0)=+423/-1`. **`10c all_soft(3.5/3.5): sud=183`** (assertion requires `0`; `10d..10f` stopped after `10c` failure; in targeted check on `10f`, `case6b` crossing was `+23/-24` and `out20 = 4/6941`). |
| `test_11_change_log_56_one_sided_outer_evidence_and_shading_control` | PASS | `Case A: sud=228, +163/-28/s37 (85.3%), wide_right=140, sym_cap_kept=8/163`. `Case B1: 0/811, 0, 0, 0`. `Case B2: 0, 0`. `Case C: wide_n=145 (0.876), narrow_n=0 (wrong_hc=0)`. |
