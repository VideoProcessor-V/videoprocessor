# VP-V

All VP-V code lives in this folder (owner 2026-10-24). Bill's VideoProcessor code stays where it
is, in `src/VideoProcessor-*`. It reaches into VP-V only through a few clearly commented hooks,
each an `#include <VP-V/...>` with a comment naming the folder.

| Folder | What lives there | How it connects |
|---|---|---|
| [`build/`](build/README.md) | Root MSBuild wiring (`Vpv.Directory.Build.targets` + per-project `*.items.props`) | Imported via 1 line in root `Directory.Build.targets`; zero edits to any Bill `.vcxproj` |
| [`core/`](core/README.md) | Pipeline skeleton: slot table, module contracts, order validator, lock-free `ExtensionHub` / `HostAtomicWordSlots` seqlocks, `SkeletonAcquire` memo/arena, delay budget, per-slot timing, and "Fallbacks engaged" (`FallbackStatus.h`) | Compiled into VP-V renderer/test targets; GUI and renderer share `FallbackStatus.h` and `StatusText.h` |
| [`host/`](host/README.md) | Renderer host adapter wall (`VpvHostImpl.cpp`, `LvrHostAccess.inl`, `VpvHostState.h`, `VpvHostBridge.h`, `VpvLvrSeam.h`) | Compiled in its own translation unit (`VpvHostImpl.cpp`) outside Bill's `LibplaceboVideoRenderer.cpp` TU; Bill's renderer calls single-line `// VPV-HOOK` entry points (`70` exec statements across `14` Bill files total) |
| [`segments/`](segments/README.md) | Entrance/Output segment runners (`EntranceSegment`, `OutputSegments`, `OutputSegmentsMerge`, `CoreSegments.inl`, `CoreSegmentCaches`) | Invoked by `VpvHostImpl.cpp` on the VP-V pathway; strictly bypassed on the Original pathway (`Original == Bill` bit-identical) |
| [`modules/`](modules/README.md) | Self-contained pipeline modules (`colour/`, `control/`, `drive/`, `input/`, `motion/`, `output/`, `repair/`, `scaling/`): each with `README.md`, `MANIFEST.json`, standalone `tests/`, and C++/GLSL/HLSL code | Wired via `VpvRendererCommon.items.props` and `ExtensionHub`; most modules run standalone on a raw `pl_gpu` or CPU buffer without Bill's renderer |
| [`nets/`](nets/README.md) | VP-side neural net runner (`PlNetRunner`, `NetFusion` WG-uniform gated compute, package/fingerprint loader, CPU reference executor) | Serves neural repair/scaling evaluation arms and fusion paths; compiled into renderer and tests |
| [`abi/`](abi/README.md) | Extension ABI (`vpv.*.v1` interfaces behind `IVideoRenderer::QueryExtension`, `VpvHostCalls`, `VpvPluginGuard`, `RendererAbiBridge`, sidecar TCP RPC) | Keeps Bill's `IVideoRenderer` vtable untouched; GUI and adapters call `VpvCalls::*` |
| [`gui/`](gui/README.md) | VP-V GUI integration: Ctrl+I status adapter (`VpStatusAdapter`), detached `VpvConfigDialog` (sibling `vpv.cfg`), Live Activity Corner Toast, crash-state / diagnostic reports | Connected to `VideoProcessorDlg.cpp` / `ConfigEditorWindow.cpp` via single-line hooks and `SetWindowSubclass` |
| [`config/`](config/README.md) | VP-V settings schema, validation, sibling `vpv.cfg` loader/migration (`VpvSidecarConfig`, `VpvSchemaValidation`) | Keeps Bill's `VideoProcessor.cfg` / `ConfigEditorCore` untouched |
| [`tests/`](tests/README.md) | VP-V CPU, WARP, hardware GPU, 14-case Bill Original-pathway matrix, and Virtual HDMI Chaos Soak suites | Compiled by `VideoProcessor-TestBeta.dll` and `VideoProcessorConfigTests.exe` |

## Conventions (the reference example for future modules)

- **Includes** go from the `src` root: `#include <VP-V/core/SlotRegistry.h>`. The root
  `Directory.Build.targets` adds `src` to every project's include path.
- **Shared headers are C++14.** The test project compiles as C++14, so they use no
  `std::optional`, `string_view` or inline variables.
- **Why-comments, not what-comments.** Each file starts with why it exists and which design
  decision it implements (`docs/decisions/ADR-*`).
- **Small focused units:** one job per header.
- **No magic numbers:** derive from measured rates (ADR-0018).
- **One fallback pattern:** "Fallbacks engaged" (`core/FallbackStatus.h`).
- **File header (owner 2026-10-25):** new VP-written files carry
  `Copyright(C) 2026 VP-V contributors` and `SPDX-License-Identifier: GPL-3.0-only`. Files that
  exist in Bill's upstream beta keep their own header and are never edited for this.
- **Slot data:** `docs/design/slots.json` is authoritative for slot ids, order, zones and keys.
  `core/PipelineSlots.h` mirrors it, and `python tools/check_module_manifests.py` fails on any
  drift.
- **Migration:** legacy code moves here one module at a time, only when touched (ADR-0017).
  Each move is a `git mv` plus the project, include, manifest and master-list updates in the
  same commit.

- **Moved files:** [`docs/design/migration-path-map.md`](../../docs/design/migration-path-map.md)
  maps every migrated file's old path to its new one (dated agent reports and audits keep the old
  paths).

## Where to start reading

1. `docs/design/VP-pipeline-final.md`: the design, by units.
2. `core/README.md`: how the skeleton runs a frame.
3. `modules/<unit>/<slot>/README.md`: one slot's contract.
