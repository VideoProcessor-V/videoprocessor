# Stage 2 Wiring Context

Exact Stage 2 wiring outside `stations/step1_depth.py` (`settings.json`, `cache.py`, `stations/pipeline.py`).
All Stage 1 files (`ops.py`, `stations/blur_width.py`, `stations/focus_edge_switches.py`, `stations/station3_things_order.py`) are frozen and untouched.

## 1. `settings.json`
`depth_first` is registered at Station 1 with `default: false`, `off_value: false`, `ablate_in_best: false`, and is NOT enabled in presets `F`, `L12`, or `BEST`.

## 2. `cache.py` (`STATION_CODE_FILES`)
```python
STATION_CODE_FILES: Dict[int, Tuple[str, ...]] = {
    1: (
        os.path.join("stations", "station1_time.py"),
        os.path.join("stations", "step1_depth.py"),
        os.path.join("stations", "blur_width.py"),
        os.path.join("stations", "focus_face_hook.py"),
    ),
    2: (os.path.join("stations", "station2_motion_in.py"),),
    3: (os.path.join("stations", "station3_things_order.py"),),
    4: (os.path.join("stations", "station4_thing_motion.py"),),
    5: (os.path.join("stations", "station5_background.py"),),
    6: (os.path.join("stations", "station6_drawing.py"),),
    7: (os.path.join("stations", "station7_limits_checks.py"),),
}
```

## 3. `stations/pipeline.py` (Read-only Stage 2 hook BEFORE Station 2)
```python
 306:         eff_source = build_effective_source(source, time_out, step=step)
 307: 
 308:         # Optional Step 1 (Depth-first, Change Log #54 Stage 2): strictly BEFORE motion, read-only in Stage 2
 309:         step1_depth_out = None
 310:         if bool(sw.get("depth_first", False)):
 311:             from stations.step1_depth import run_step1_depth_frame
 312: 
 313:             Y_step1 = eff_source.frame(time_out.pair_k)[0]
 314:             step1_depth_out = run_step1_depth_frame(Y_step1, cut_before=None)
 315: 
 316:         # Station 2 — Motion in
 317:         motion_in = _run_stage(
 318:             2,
 319:             lambda: run_station2_motion_in(eff_source, time_out, sw, self.device),
 320:         )
 321: 
 322:         # Station 3 — Things and order
 323:         things_out = _run_stage(
 324:             3,
 325:             lambda: run_station3_things_order(eff_source, time_out, motion_in, sw, self.device),
 326:         )
 327: 
 328:         # Station 4 — Motion of a thing
 329:         thing_motion = _run_stage(
 330:             4,
 331:             lambda: run_station4_thing_motion(eff_source, time_out, motion_in, things_out, sw, self.device),
 332:         )
 333: 
 334:         # Station 5 — Background
 335:         bg_out = _run_stage(
 336:             5,
 337:             lambda: run_station5_background(eff_source, time_out, motion_in, things_out, sw, self.device),
 338:         )
 339: 
 340:         # Station 6 — Drawing
 341:         draw_out = _run_stage(
 342:             6,
 343:             lambda: run_station6_drawing(eff_source, time_out, motion_in, things_out, thing_motion, bg_out, sw, self.device),
 344:         )
 345: 
 346:         # Station 7 — Picture limits and checks
 347:         final_out = _run_stage(
 348:             7,
 349:             lambda: run_station7_limits_checks(
 350:                 eff_source, time_out, things_out, thing_motion, bg_out, draw_out, sw, self.device, motion_in=motion_in
 351:             ),
 352:         )
 353: 
 354:         final_out.station_time_ms = st_time
 355:         final_out.station_compute_ms = st_compute
 356:         final_out.station_cache_hit = st_hit
 357:         if step1_depth_out is not None:
 358:             final_out.diagnostics["step1_depth"] = step1_depth_out
 359:         return final_out
```
