# Entry #34 — Product `kFocusMap` & `kFaceMask` Offline Inputs (`dj-base/inputs/`)

Pure-CPU offline bridge, dumper, and side-by-side contact-sheet tooling that produces and verifies
the **exact unchanged VP-V product outputs** from `C:\dev\vp-train2-build` (commit `985feb71c`,
strictly read-only):

- **`kFocusMap`** (`ProductId = 32`, token `"focus_map"`, `FocusMap::kUnitVersion = 2`):
  computed via unchanged `RegionEvidence::ComputeFrame`, `RegionEvidence::BusyEdge::SobelMagnitude`,
  `FocusMap::EdgeSums`, `FocusMap::ComputeGrid` (`FocusMap::Params{}`), and `FocusMap::Pack`.
- **`kFaceMask`** (`ProductId = 37`, token `"face.mask"`, `FaceMask::kUnitVersion = 1`):
  computed via unchanged `FaceMask::BuildModelInput`, `FaceMask::Detector` with `FaceMask::Backend::Cpu`
  (ONNX Runtime CPU reference EP, `maxModelWidth = 640`, default `FaceMask::DecodeParams{}`, model
  `D:\codex\models\yunet\face_detection_yunet_2026may.onnx`), and `FaceMask::Pack`.

All tooling is pure CPU (NumPy + OpenCV + MSVC C++17 CLI bridge). It never imports PyTorch, never
touches CUDA or DirectML, and never modifies `C:\dev\vp-train2-build` or any frozen `dj-base` file.

## Files

| File | Purpose |
|---|---|
| `cpp/vpv_focus_face_bridge.cpp` | Read-only C++17 CLI bridge (`--self-check`, `--run-batch`) using 64-bit seeks (`_fseeki64`) for >4 GiB HFR `.yuv`/`.y4m` files and exact bit-depth conversion (`10-bit` verbatim, `8-bit << 2`). |
| `focus_face_places.json` | Authoritative 50-place manifest (18 `O01..O18` owner faces, 26 `B01..B26` stock places, 6 4K HFR races) + 9-place `sheet_places` list. |
| `focus_face_bridge.py` | Transitive-include SHA-256 caching, on-demand MSVC compilation into `%TEMP%\dj_base_focus_face_bridge\<sig>\`, strict fail-closed binary unpackers (`unpack_focus_map_bin`, `unpack_face_mask_bin`), exact 64-bit byte offsets, and native YUV420 reader. |
| `focus_face_dump.py` | Parallel pure-CPU dumper running mandatory `--self-check` first and emitting `.bin`, `.npy`, `_meta.json`, and `focus_face_dump_index.json`. |
| `focus_face_sheet.py` | Pure-NumPy/OpenCV sheet renderer reading dumped `.bin` files verbatim (zero recompute) to produce `sheets/focus_face_sheet.png`, `sheets/focus_face_motion_blur_detail.png`, and `sheets/focus_face_sheet_metrics.json`. |

## Binary Layouts

- **`focus_maps/<place_id>/frame_<idx:04d>.bin`**:
  `gw * gh * 8` bytes (`B = RegionEvidence::BlockSizeFor(height)`: 8 px @ `<=760p`, 16 px @ `<=1527p`,
  32 px @ `4K`; `gw = ceil(W / B)`, `gh = ceil(H / B)`). Each 8-byte block is little-endian
  `(u16 defocus / 65535, s16 delta / 32767, u16 confidence / 65535, u16 flags)`.
  Companion `_in_focus_conf.npy` stores `float32 (gh, gw, 2)` `[1 - defocus, confidence]` (zeroed where `!(flags & kValid)`).
- **`face_masks/<place_id>/frame_<idx:04d>.bin`**:
  `656 + cw * ch + sw * sh` bytes (`cw = ceil(W / 16)`, `ch = ceil(H / 16)`, `sw = ceil(W / 4)`, `sh = ceil(H / 4)`):
  16-byte header (`magic = 'FACE'`, `version = 1`, `cell_px = 16`, `flags`, `cw`, `ch`, `face_count`, `soft_px = 4`, `0`),
  `32 * 20` bytes of `{x0, y0, x1, y1, score}` float32 source-pixel boxes, `u8 (ch, cw)` cell map, `u8 (sh, sw)` quarter-res soft mask.
  Companion `_cells.npy` and `_soft.npy` unpack those planes verbatim.

## Commands (Pure CPU)

```powershell
# 1. Verify bridge compilation + in-memory product self-check:
python -I -B D:\codex\reviews-scratch\dj-base\inputs\focus_face_dump.py --self-check-only

# 2. Dump the 9 Entry #34 sheet places (sheet frame + predecessor for temporal delta):
python -I -B D:\codex\reviews-scratch\dj-base\inputs\focus_face_dump.py --subset sheet --workers 4

# 3. Render both contact sheets and quantitative diagnostics JSON:
python -I -B D:\codex\reviews-scratch\dj-base\inputs\focus_face_sheet.py

# 4. Dump all 50 places (all stored frames, skipping already-verified frames):
python -I -B D:\codex\reviews-scratch\dj-base\inputs\focus_face_dump.py --subset all --workers 4 --skip-existing
```
