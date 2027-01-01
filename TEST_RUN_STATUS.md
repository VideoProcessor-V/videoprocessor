# Entry 63 Part A Baseline Status (`blur_width.py` + `step1_depth.py`)

Base commit for Change Log #63 Part A ("the ruler is too short: blur scale without an upper limit, grain is not an edge, region-based side width").

## Key Baseline SHA-256 Checksums
- `stations/blur_width.py`: `d996b69d81d52eb82e64ff8ec625f8413055bf32596e5bdd850b19e15a6173de`
- `stations/step1_depth.py`: `ed32df44699f8ab3a31664df5f4ead3c84a9bf329398ab87132fa4c32afd5dcd`
- `tests/test_step1_depth_cpu.py`: `32309819349cfa51f443b5a3dab84ce6acff809ef03e936b2dfc09970fc99dc8`
- `ops.py` (FROZEN): `450edcc4aa24fd5b38b9355da5b4d2996631e3ef5ba1fcb3b5944ea6873004d5`

## Current Pure-CPU Suite Status (Pre-Entry 63 Part A)
- `tests/test_one_pass_edges_cpu.py`: **8 / 8 PASS** (Stage 1 regression — MUST remain 8/8 PASS!)
- `tests/test_focus_face_wire_cpu.py`: **12 / 12 PASS** (Stage 1 regression — MUST remain 12/12 PASS!)
- `tests/test_step1_depth_cpu.py`: **12 / 13 PASS** on Windows (`12 / 12` runnable PASS on Linux; Windows `test_3` multi-grain spread `83 > 74` noted and left red per Change Log #63).

## Frozen Files (DO NOT MODIFY)
- `ops.py`, `stations/focus_edge_switches.py`, `stations/station3_things_order.py`, `settings.json`, `cache.py`, `stations/pipeline.py`, `tests/test_one_pass_edges_cpu.py`, `tests/test_focus_face_wire_cpu.py`
