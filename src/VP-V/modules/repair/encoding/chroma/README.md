# repair.encoding / chroma (Slot 70)

- **Governing release (2026-12-26):**
  - `STEADY` is the one colour enlargement (slot 120) and the VP-V **default ON** (`chroma_upscale_vp = steady`).
  - `BasicChroma` (Lanczos 3) stays active as the visible fallback and selectable option (`chroma_upscale_vp = lanczos3`).
  - `libplacebo` stays selectable (`chroma_upscale_vp = off`).
  - `ChromaCfl` is preserved non-default (not deleted).
  - Original pathway stays Bill's verbatim (`chroma_upscale_vp = off`, `chroma_repair = off`).
- **CR-2 (motion repair slot):** empty bit-exact pass-through (`NullPassThroughLaw` = `"passthrough-empty"`, exact `0.0f` delta map). Zero repair formula invented.
- **CR-3a..3e (player-upsample undo):** **log-only by default** (`logOnly = true`). Acts only when exactly one `(filter, siting)` candidate reproduces delivered colour within rounding bound and others do not. 8-bit colour is kept strictly separate in all log lines (soft-colour undo loss up to ~5.9 dB). `PlayerUpsampleUndoGpu` uses distinct VRAM user ID `kUserChromaUndo` (never `kUserBasicChroma`) and prefers 16-bit integer `UNORM` textures (never half float).
- **Siting policy:** stated siting wins; none stated -> `left` (SDR) / `top-left` (BT.2020 PQ). Luma inference may **warn only, never switch** (old CR-3 switching withdrawn).
- **Private texture note:** `PlayerUpsampleUndoGpu` allocates its coded-grid `UNORM16` and `revertedMask` textures directly under `VpSkeleton::kUserChromaUndo`; migrates in SA6/SA7/SA8/SA12.
