# Stage 2 (`stations/step1_depth.py`) Audit Snapshot

Self-contained CPU snapshot of Stage 2 (Change Logs #54, #55, #56 + `DEJUDDER-DESIGN.md` points 8–35).

## Files
- **Primary Subject (Editable):** `stations/step1_depth.py`
- **Stage 2 Wiring (Editable only if wiring/cache defect proven):** `settings.json`, `cache.py`, `stations/pipeline.py` (summarized in `stage2_wiring_context.md`)
- **Stage 2 Red-Team CPU Test Suite:** `tests/test_step1_depth_cpu.py`
- **Stage 1 Frozen / Read-Only References (DO NOT MODIFY):** `ops.py`, `stations/blur_width.py`, `stations/focus_edge_switches.py`, `stations/station3_things_order.py`, `tests/test_one_pass_edges_cpu.py`, `tests/test_focus_face_wire_cpu.py`
- **Design Specifications:**
  - `specs/DEJUDDER-DESIGN.md`
  - `specs/change_log_54_order_depth_first.md`
  - `specs/change_log_55_stage1_accepted.md`
  - `specs/change_log_56_stage1_impact.md`
- **Raw Local CPU Test Status:** `TEST_RUN_STATUS.md`

## Running Synthetic CPU Tests Locally in Sandbox
All 11 synthetic/unit tests in `tests/test_step1_depth_cpu.py` run purely on CPU with `numpy`, `opencv-python`, and `torch` (`CUDA_VISIBLE_DEVICES=-1`):
```bash
CUDA_VISIBLE_DEVICES=-1 python -m unittest tests.test_step1_depth_cpu.TestStep1DepthCPU.test_1_seven_synthetic_cases_three_grains
```
Note: `test_4` and `test_6` reference local 4K video clips not included in this repository.
