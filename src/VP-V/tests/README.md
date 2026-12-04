# VP-V tests

VP-V unit tests. Each runs on the CPU unless its name says GPU.

- **Build.** `VideoProcessor-Test` compiles the files in this folder via `src/VP-V/build/VideoProcessor-Test.vcxproj.items.props` (under the filter "VP-V").
- **Run.** Run them single-threaded, with
  `vstest.console.exe x64\Release\VideoProcessor-Test.dll /TestCaseFilter:FullyQualifiedName~PipelineSkeletonTests /Logger:trx`.
- **Layout:**
  - Top-level `src/VP-V/tests/*.cpp`: core skeleton, settings/fingerprint goldens, scheduler/VRAM governor, hub/ABI, and compliance suites (including `PipelineSkeletonTests.cpp`, `SettingsDefaultsGoldenTests.cpp`, `SettingsFingerprintStructureTests.cpp`, `PrivateTextureScanTests.cpp`, `SkeletonAcquireTests.cpp`, `QueueWindowTests.cpp`).
  - `suite/`: integrated CPU/feature test suites (including `P3CpuConcurrencyTests.cpp`, `P3CpuHotPathParityTests.cpp`, `P3CpuCol04ParityTests.cpp`, `NearDupUnitsTests.cpp`, `TextureRestoreTests.cpp`, `GrainPreservationTests.cpp`).
  - `harness/`: renderer DLL capture-harness and soak tests (`RendererCaptureHarnessTests.cpp`, `OriginalPathwayMatrixTests.cpp`, `VirtualHdmiSoakTests.cpp`, `VirtualHdmiExhaustiveSoakTests.cpp`).
  - `hooks/`, `gpu/`, `beta_gpu/`, `golden/`, `support/`: hook-layer tests, GPU timing/parity helpers, `VideoProcessor-BetaTestsHost` suites, checked-in goldens, and shared CPU test models (`DetailPulseModel.h`, `TextureRestoreModel.h`).
- **Module tests.** A module's own standalone tests live in `src/VP-V/modules/<unit>/<slot>/tests/` (and `v2/tests/` for TD v2).
- **VP hook tests moved out of Bill's LibplaceboLutParserTests.cpp** (feat/lut-tests-out):
  the VP-0173 validation filter in Bill's `docs/VP-0173-validation.md` no longer reaches them.
  To run them with that check, add `|FullyQualifiedName~HookTests` to its `/TestCaseFilter`
  (Bill's document itself stays unchanged).

## Cheap checks (seconds, CPU, stdlib Python; every package before its queue line, every train)

All run from the repository root with `python -I` (or `python -B`); each exits 1 on a hit and prints one machine-readable
summary line. Their own tests are `tools/test_check_*.py` (`python -I tools/test_check_hook_gating.py`).

| Check | Rule | What fails |
|---|---|---|
| `tools/check_readme_vs_code.py --strict` | N8 README sync | module `README.md` metadata or `live_files` drift vs `MANIFEST.json` / disk |
| `tools/check_test_categories.py` | category traits | `RequireOrSkip(Footage\|Bench\|Corpus)` test missing matching `[TestCategory(...)]` or `Cpu` naming drift |
| `tools/check_test_tamper.py --strict` | test integrity | unwaivered edits to guarded tests, goldens, baselines, or checkers |
| `tools/check_shared_units.py --strict` | shared units | a shared-unit law without its registration / tests |
| `tools/check_master_settings.py --strict --base-ref <merge-base>` | settings docs | a new key without its README Settings row |
| `tools/check_motion_bypass.py` | rule 21 | a new private motion estimation outside `modules/motion` |
| `tools/check_module_manifests.py` | manifests | slots.json / MANIFEST / components-master.json drift (`--write` regenerates) |
| `tools/vp_footprint.py --budget docs/audit/footprint-budget.json --head <tip>` | footprint ratchet | stray (untagged) VP lines in a Bill file above its ceiling |
| `tools/check_hook_gating.py [--rev <tip>]` | hook gating (owner 2026-11-11) | a `VPV-HOOK` statement in a Bill-owned production file that is not inert in the Original pathway: not inside the canonical guard (`!pipelineSlots.OriginalPathway()`, `Runs(<Vp slot>)`, an early return), not a call to a `// VPV-GATED` function with a verified `if (originalPathway) return;`, and not on its allow-list (callee / site, reason + proof, printed). Untagged VP-namespace lines in Bill files are listed (`--fail-untagged` fails them). `--rev` checks a git tip without a checkout. With `--since <merge-base>` it also fails (`N new untagged VP-V references in Bill files`, file:line) on an added, untagged line in a Bill-owned production file naming a symbol declared in `src/VP-V/**/*.h` that Bill's baseline does not use (limits: see the checker's docstring). |

Additional compliance checks in `tools/`: `check_bill_statements.py`, `check_config_placement.py`, `check_fallback_coverage.py`, `check_precision.py`, `check_private_copies.py`, `check_public_hygiene.py`, `check_pure_move.py`, `check_trx_coverage.py`, `check_ar_transition.py`, `check_bespoke_skips.py`, `check_general_not_fixed.py`, `check_launcher_workarounds.py`, `check_ldet_replay.py`.
`tools/run_chain_gate.ps1` runs the data checks (tiers, slot matrix, dimensions, pairwise, module READMEs,
manifests, hook gating) before the GPU chain gate. `tools/run_soak.ps1` runs the live capture soak (with `-ShadowObserve` for AI shadow monitoring).

## CPU defaults golden

`SettingsDefaultsGoldenTests` (CPU tier) evaluates fixed configurations with the renderer's own
loader (the settings exports of `vprenderer\VideoProcessorVPRenderer.dll`, no device): the empty
config, the repository sample `VideoProcessor.cfg`, `[vpv] pipeline_original_pathway: on`, and each
global tier Classic / Low / Mid / Upper (every tiered unit's preset keys). For each it records the
settings dump and the effective-settings fingerprint as `fp[NNN]=value` lines (the identity and path
fields are stripped), then the tier defaults and the Original pathway overrides. The text is compared
with `golden/cpu-defaults.golden.txt` (checked in).

- A mismatch fails with the first 20 differing lines.
- **Review rule:** a differing line is either a bug or an intended default change. Keep it only if the
  owner-visible behaviour is meant, then regenerate with `VP_TEST_REGOLDEN=1` (the test rewrites the
  source-tree golden, logs `REGOLDEN wrote <path>` and passes), look at `git diff` of the golden, and
  commit it with the change that caused it.
- Not covered: no input-profile mode is selectable for an unknown source (the loader takes the first
  profile), so there is no per-mode case.

`SettingsFingerprintStructureTests` (same tier) checks that every validated key (and every `[vpv]` key)
changes the fingerprint, that the table defaults are valid and match the renderer, and that every VP-V
key is in `docs/settings/VP-settings-reference.md`. Its allow-lists carry a reason per entry (`GAP:` =
a real gap, reported); stale entries fail.

## Frozen references (r6, Bill v1.4.02, B3-on)

The GPU comparison tests need renderer DLLs built from frozen commits. References are never
committed, never built inside a source tree you are working in, and never deployed.

1. Make a separate clean worktree under `D:\codex\videoprocessor\` for each reference (never in a
   shared or existing checkout):
   - **r6:** branch `fix/r6-baseline` (existing worktree `fix-r6`; confirm the commit with
     `git rev-parse fix/r6-baseline`).
   - **Bill v1.4.02:** Bill's `v1.4.02-beta` (`origin/v1.4.02-beta`; the repository has no tag of that
     name, so record the commit you picked; the existing `bill-v1.4.02` worktree sits on another commit).
2. Build x64 Release (`MSBuild.exe VideoProcessor.sln /t:Build /m:4 /p:Configuration=Release /p:Platform=x64
   /p:MagewellSdkRoot=<SDK> /v:minimal`, with the build-slot rules).
3. Copy the whole `vprenderer` folder (renderer DLL and its dependencies) out of the source tree to a
   reference folder, for example `D:\codex\references\<name>\vprenderer\`.
4. Record internally (not in the repository): the commit, and the SHA256 of
   `VideoProcessorVPRenderer.dll`.
5. Environment variables for the GPU tests (run on the GPU machine only):
   - `VP_TEST_BASELINE_RENDERER_DLL` = the reference VP-V renderer DLL (the build before the change under
     test; used by `ByteIdenticalToTheR6BaselineWithThePlaceholdersOff`). `VP_TEST_BASELINE_CONFIGS=extraction`
     adds the W6 extraction configurations (lane on/off, render_ahead, lane + resync_event, Original).
   - `VP_TEST_BILL_RENDERER_DLL` = the Bill v1.4.02 renderer DLL (used only by
     `OriginalPathwayByteIdenticalToBill`; see the note below).
   - `VP_TEST_ENTRANCE_ONCE=1` = run the harness test with `[vpv] pipeline_entrance_once: on` (B3-on);
     the B3-on reference is the picture hash set recorded with it.
   - `VP_TEST_DETERMINISM_SUBSET=1` = per-merge subset of the determinism run-twice test.
6. Regenerate a reference only deliberately: r6 and Bill never (they are frozen); the B3-on reference
   only after an owner-accepted picture change. Without a variable (or with a missing file) the matching test
   logs `SKIP-NO-BASELINE`; with a DLL of another plugin API it logs `SKIP-INCOMPATIBLE-BASELINE`. Both come from
   `HardwarePrerequisites::Kind::Baseline` / `Kind::BaselineIncompatible`: the test passes on an ordinary run, FAILS
   under `VP_TEST_REQUIRE_HARDWARE=1` or `VP_TEST_REQUIRE_ALL=1`, and the chain gate (`tools/run_chain_gate.ps1`,
   which sets REQUIRE_HARDWARE and passes `-BillRendererDll` / `-BaselineRendererDll`) fails on both markers.

**Bill build note.** The harness drives a renderer DLL through this build's plugin ABI, so only a build with the same
`VP_LIBPLACEBO_PLUGIN_API_VERSION` can be compared (the test reads the DLL's `VideoProcessorLibplaceboGetApiVersion`
first). Bill's `v1.4.02-beta` tip a591ad3b5 has API 34, equal to this build's, so the comparison runs (recipe and hashes:
`bill-a591ad3b5\README.txt` in the local baselines folder). Bill's config schema has no `capture_path` or `$source_rate`, so both
sides render with a plain configuration (no input-profile section, no `capture_path`).
