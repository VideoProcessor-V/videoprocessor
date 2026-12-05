# VP-V unit: repair

Encoding repair at the encoded resolution (net A / VP restore / off), deband, and the texture-restore add-on.

One folder per slot below. Each slot's README.md is its module doc, and its MANIFEST.json holds
its components and its live file list. The order and zones come from docs/design/slots.json;
see src/VP-V/core/README.md for how the skeleton runs them.

| Order | Slot | Status | Zone | Purpose |
|---|---|---|---|---|
| 70 | [encoding](encoding/README.md) | placeholder | front_end | Remove codec damage (blocking, ringing, mosquito, smear) at the ENCODED resolution, where the damage lives. |
| 80 | [deband](deband/README.md) | built | front_end | Remove banding at source resolution, after repair (cheaper and correct for source-resolution bands). |
| 90 | [texture_restore](texture_restore/README.md) | built | front_end | Long-memory add-on on A's output: texture restore (~2 s peak-hold fine-band reference along vectors) and breathing reduction (detail_pulse_stabilise, the GOP pulse). |
| 85 (draft) | [grain_split](grain_split/README.md) | draft | none yet | Shared grain-free picture (`clean = base + f D`, `G = Y - clean`) and band memo (`kP10GrainSplit`, `kP10cGrainSplitChroma`, `kP10gGrainLevel`, `kBandMemo`); owner fills are registered in `HubBootstrap.cpp` and consumed by `deband`, `texture_restore`, `temporal_detail`, and `motion`. |
| 90 (draft) | [temporal_detail](temporal_detail/README.md) | draft | none yet | Successor of `texture_restore`: includes v1 CPU reference (`TemporalDetail*.h`) and library-ready Temporal Detail v2 (`v2/`, luma + chroma CPU/GPU compute engines and 18 declared v2 config keys). Not in `slots.json` and not yet wired to the live renderer (`TdProducts::kEngineRequestedToday` is `false`). |
| 95 (draft) | [stack](#repair-stack-order-folded-in-from-repairstack-r2-m-e-was-repairstack-draft) | draft | none yet | The repair-stack ORDER as one explicit, tested declaration: temporal detail -> deband -> contrast recovery (WP9); deband is the fallback layer under temporal detail. Pure declaration, no pass, no call sites. |

## Repair stack order (folded in from `repair/stack`, R2 M-e; was `repair.stack`, DRAFT)

The order of the repair stack as one explicit, tested declaration: **temporal detail -> deband -> contrast recovery** (WP9). Deband is the
fallback layer under temporal detail. Pure declaration (`RepairStackOrder.h`): no pass, no slot, no key.
Unit: repair (root: `RepairStackOrder.h`, test `RepairStackOrderTests.cpp` beside it) | draft, no slot, no call sites in the renderer | hook: n/a (it orders existing stages).

### Settings

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| (none) | | | | | | | | |

### Tier read-back note (DPTR-OFF, 2026-11-11)

Since detail_pulse_stabilise and texture_restore are off in every tier (doc 91 :106, decision log 11-11 evening), the Repair presets collapse: Classic == Low and Mid == Upper (identical key sets). Tier read-back is computed from the saved values and reports the lowest match, so the Config shows Classic and Mid; the global Upper still reads Upper (MatchGlobal treats identical presets as equal). Waiver DPTR-W1/W2. Trigger to restore a distinct key: Upper regains a distinct key when TD lands.

### Environment and diagnostics

| Name | Purpose | Default | Scope (test/debug/runtime) |
|---|---|---|---|
| (none) | | | |

### Products

None made. The order is read against the catalog's pathway order (`core/ProductCatalog.h`: temporal detail repair 10, debander repair 40,
contrast recovery need repair 55; a test compares the rows) and the slot table (`core/PipelineSlots.h`: repair.deband 80,
repair.texture_restore 90; temporal detail and contrast recovery are not slots).

### The order and why

1. **Temporal detail first.** It rebuilds structure from the anchors; everything after works on the repaired picture.
2. **Deband second, as the fallback layer.** Where temporal detail covered a block (`td.maps` validity / stability) the debander does not
   deband it a second time; where temporal detail is absent it debands everywhere, exactly as it does today.
3. **Contrast recovery last**, on the debanded picture.

The earlier text (doc 62 section 3.4, Stack A) read deband -> temporal detail -> contrast recovery (`LegacyOrder()`); only the position of
temporal detail moved. Deband and contrast recovery keep their relative order, which is why today's behaviour (temporal detail not built)
is byte-identical: the layers that run are {deband, contrast recovery} in both declarations.

### Status and fallbacks

`Decide(tdRequested, tdUsable, tdReason)` gives the plan for a frame.

| State | Layers that run | Status |
|---|---|---|
| temporal detail not requested (today: no key asks for it) | deband, contrast recovery | none (not a fallback; byte-identical) |
| requested and usable | temporal detail, deband, contrast recovery | none |
| requested, products absent / stale / of another unit version | deband (the fallback layer, everywhere), contrast recovery | "Repair stack: temporal detail -> deband -> contrast recovery; temporal detail unavailable (<reason>), deband runs everywhere as the fallback layer" |

API present, not wired (TD v2 unwired): `StackStatusLine()` and `TdProducts::SyncRead` have no host caller today (TD is off).\nThe debander exposes it as `VpDebander::Module::StackPlan()` / `StackStatusLine()` (the plan from its own temporal-detail read, which also
engages `product.debander [td: <cause>]` through `TdProducts::SyncRead`). The host appends `StackStatusLine()` to the "VP deband" status
line when the engine becomes requestable; that one-line call site is in the renderer's status zone and is listed as an open item of the
wave-S2 skeleton package (it is a no-op today: the line is empty while nothing is requested). Recovery is by itself.

### Not in this unit

WP4b (`DebandRef.h`), WP5b and WP8 are deferred (coordinator, 2026-11-07): the deband and contrast-recovery reference rewrites are not
touched here, only the order is declared.

### Tests

`RepairStackOrderTests.cpp` (VideoProcessor-Test, CPU only): the order table (the three layers once each, ranks, precedes), the legacy
order differs only in the position of temporal detail, today's layers equal in both orders, the plan for every temporal-detail state, the
catalog pathway order agrees, the debander's plan is today's (nothing requested, no line). Command:
`vstest.console.exe x64\Release\VideoProcessor-Test.dll /Tests:RepairStackOrderTests /Logger:trx`.
