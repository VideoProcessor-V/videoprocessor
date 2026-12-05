# Face mask (`input.source_analysis.face`, product `face.mask`)

Unit: **input / source_analysis** | status: **built, default OFF until measured** | product id **37** (`kFaceMask`, the end of the fixed table) | owner lane: TD lead's face coder (brief C)

## Purpose / why

One shared answer to "where are the faces in this frame", computed **once per source frame** on the decoded source (before the repairs) and read by every module that must treat faces differently (owner 2026-11-28 19:45 / ~20:50: a shared skeleton product, not a TD-private detector). One producer, many readers (the grain-map rule, owner 10-31).

## How it works

1. The skeleton module registers the tap sink `"face"` on the SourceFrameTap (the same decoded luma plane the analysis lane reads; 10-bit studio analysis codes) only while `face_detect = on`.
2. The sink hands the frame to a single-slot mailbox (latest frame wins; a replaced frame is counted as skipped) and returns at once.
3. The unit's own worker thread area-averages the luma to the network input (width 640, height to the aspect, padded to a multiple of 32), replicated to B, G, R (the subtitle-detector precedent), and runs **YuNet** (`face_detection_yunet_2026may.onnx`, OpenCV Zoo, MIT) through ONNX Runtime's **DirectML** execution provider (dynamic load of `onnxruntime.dll` / `DirectML.dll` beside the exe; no link dependency).
4. The heads are decoded with OpenCV FaceDetectorYN's law (score = sqrt(cls x obj), threshold 0.5, NMS IoU 0.3), mapped back to source pixels, rasterised and packed (`FaceMask.h`).
5. The owner fill of `kFaceMask` answers `Acquire(kFaceMask, seq, Cpu)` from the result ring (16 frames). It never runs the network on a reader's thread.

The ORT **CPU** execution provider is the reference (tests); DirectML on WARP is checked against it (FaceMaskWarpTests). There is no silent CPU fallback in production.

## Products

| product | id | form | per frame | lag | producer | readers |
|---|---|---|---|---|---|---|
| `face.mask` | 37 | CPU record, system RAM | header 16 B + 32 boxes x 20 B (656 B fixed), u8 confidence per 16-px cell (0 = no face .. 255 = face; score x cell coverage, max over faces), u8 soft mask per 4-px texel (ellipse in the box, 25 % linear feather) | 0 | owner fill (Derived, not jobbed; reader-driven) | declared, each wired later with its own switch: TD v2 luma, TD v2 chroma, scaler, sharpening, dither (ProductCatalog rows 32-36, UnwiredConsumers) |

Layout and the reader's `View` (magic, version, grid check): `FaceMask.h`. Unit version 1 (`kExpectedFaceMaskUnit`).

## Settings

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| `face_detect` | [vpv.skeleton] | enum | off, on | off | VP-V > Developer > Pipeline & Diagnostics | off (forced; nothing registered) | `product.face_mask` ("Faces: not detected (<reason>)": runtime / model / DirectML device missing, run failed, frame not reached or evicted; stopping); `skeleton status` / Ctrl+Alt+D `faces:` line while on; invalid value: `skeleton_settings` | same on all (default off until measured) |

`face_detect = on` needs the analysis lane (`analysis_lane = on`). An invalid value keeps off and is listed with the lane's key problems.

## Fallbacks (visible, never log-only)

| case | what the reader gets | where it shows |
|---|---|---|
| `face_detect = off` (default) | no owner fill: `NoOwnerFill`; nothing decoded, no thread, no cost | memo "skeleton acquire face.mask" line if a reader asks |
| runtime / DirectML / model missing, no DirectML device, render adapter unknown or not found (the detector never runs on another adapter) | declined, `Faces: not detected (<reason>)` | Fallbacks `product.face_mask`, `skeleton status` / Ctrl+Alt+D `faces:` line, Config status |
| run failed for a frame | declined for that frame (not latched) | as above |
| frame not reached yet | non-latched pending (`ReadbackPending`), retried at the next Acquire | memo line while it lasts |
| frame skipped by the mailbox | declined, `Faces: not detected (detector did not reach this frame)` (`NotRun`) | as above |
| frame had a result but left the 16-entry ring before it was read | declined, `Faces: not detected (frame left the result ring before it was read)` (`Evicted`) | as above |
| resync / sequence restart (`Reset`) | ring, mailbox, last run error and the last-run / last-asked absences are cleared: a stale failure no longer keeps `product.face_mask` engaged; a run that was in flight across the reset writes nothing | status released until the next run |
| face_detect turned off / lane torn down while the detector is busy | `Retire`: stop is signalled and a running ORT Run is cut short (RunOptionsSetTerminate); a reaper thread joins and destroys the producer, so Reconcile / Teardown never wait on a detector stuck in `Open` | `Faces: stopping (detector busy)` while pending; a Shutdown wait over its bound (2 s) is logged and counted in the status |
| detector ran, no face | a VALID product with zero cells (flag `kDetectorRan`) | `faces:` line shows 0 faces |

Consumers that asked and did not get the product run without face protection and say so (`product.face_mask` text).

## Files

- `FaceMask.h` - the contract and every CPU stage (model input, decode + NMS, mapping, rasterisation, payload, View).
- `FaceDetector.h/.cpp` - the ONNX Runtime runner (CPU / DirectML / DirectML on WARP).
- `FaceMaskFill.h` - the producer (mailbox, worker, ring; optional detector factory for tests), the retire reaper, the owner fill, the Fallbacks decision and the status line.
- `tests/FaceMaskTests.cpp` (CPU), `tests/FaceMaskWarpTests.cpp` (WARP), `tests/FaceFixture.h` (procedural fixtures; no footage).
- Model: `face_detection_yunet_2026may.onnx` (OpenCV Zoo commit 26cc381e4, MIT, sha256 ebafce4e3c118d6554634be5c27ab333b4c047a9a8c3faf1d7cf93101c22f0f0, 229738 B). Owner decision 2026-11-29: PACKAGED, never committed. It is kept outside the source tree (a local model directory with LICENSE-YuNet.txt); packaging copies the model and its licence beside the exe from a configured source path (VP_FACE_MODEL_DIR) and verifies the sha256 recorded in the release manifest. The runtime looks for it beside the exe; the tests take `VP_FACE_MODEL` (absolute path). A missing model is the `face model not found` absence.

## Not measured yet

- Precision / recall on real footage (the lead's Step-0 harness, if the owner approves a labelled set).
- DirectML cost per run on the laptop and the 3090 at the intended operating point (shown on the `faces:` status line once on).
- HDR (PQ) sources are fed as their studio luma codes, untone-mapped; whether YuNet needs a tone curve there is an open question.
