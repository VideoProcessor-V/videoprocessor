# VP-V Host Adapter Wall (`src/VP-V/host/`)

Why this folder exists: isolates all VP-V renderer plumbing from Bill's upstream `LibplaceboVideoRenderer.cpp` (`~28,000` lines) so Bill's renderer carries only **50 executable VP-V statements** (`70` across all `14` Bill files) and zero out-of-line Bill methods.

| File | Compiled by | What it carries |
|---|---|---|
| `VpvLvrSeam.h` / `LvrHostThunk.inl` | Included via 1 `// VPV-HOOK` line in `LibplaceboVideoRenderer.cpp` | Thin inline forwarding declarations/thunks (`1,068` total TU lines in Bill's LVR TU, `-97.8%` vs pre-regraft) |
| `VpvHostBridge.h` | Shared bridge header | Typed field references (`HostBridge`) exposing only the Bill `Impl` members VP-V reads/writes |
| `VpvHostState.h` | `VpvHostImpl.cpp` (VP-V TU) | Per-renderer (`RendererState`) and per-`Impl` (`ImplState`) sidecar state plus thread-safe `VpvHostStore` |
| `VpvHostImpl.cpp` + `LvrHostAccess.inl` | Compiled strictly in VP-V's own translation unit (`VpvHostImpl.cpp`) | All `VpvHostAccess::*` host hook implementations (lifecycle, settings, ingress/queue, entrance/output segments, teardown, diagnostics) |
| `RendererExtension.h` / `RendererSettingsExtension.h` | Shared across VP-V | Generic renderer lifecycle/extension callback contract and VP-V settings struct |

## Lifecycle & Maintenance Invariants
- **Strict teardown ordering:** Derived `~Vpv::Renderer()` (`VpvRenderer.cpp`) drains `IngressGate`, then `BeforeRendererDestroying` joins `m_stopWorker`/`m_renderThread`/`m_conversionThread` and fires `VpvHostAccess::OnGpuReleased` while Bill's `m_impl` and `d3d11->gpu` are still live. Base `~LibplaceboVideoRenderer() -> RetireOutput() -> OnGpuReleased` then sees `FindImpl == nullptr` (idempotent no-op).
- **Bill rebase ergonomics:** Routine Bill updates rarely touch this folder. If Bill renames fields inside `LibplaceboVideoRenderer::Impl`, only `VpvHostBridge.h` / `LvrHostAccess.inl` need targeted field updates; none of the 39 modules under `src/VP-V/modules/` change.
- **Original pathway invariance:** Every active hook checks `OriginalPathwayOf(...)` (`// VPV-GATED`) and returns immediately with zero GPU dispatches and zero pixel mutation (`14 / 14` SHA-256 bit-identical to unmodified Bill `246353416`).
