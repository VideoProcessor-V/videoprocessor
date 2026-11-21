# VP-V host fragments

Why this folder exists: refs/112 (minimal seams) P2 cuts the VP-V lines inside Bill's renderer
(`LibplaceboVideoRenderer.cpp`) to a few fixed entry points. Code that must be compiled inside
Bill's translation unit (it names members of his file-local `Impl`) lives here and is pulled in
by ONE tagged line per fragment. Nothing here is a stand-alone header: each file is included
exactly once, at the place named in its header comment.

| File | Included by | What it carries |
|---|---|---|
| `LvrImplMembers.h` | one `// VPV-HOOK` line near the end of the `Impl` struct body | the VP-V member-FUNCTION declarations of `Impl`, moved verbatim (CC slice 12.1); bodies stay in their module `.inl` files |
| `LvrImplRenderAheadState.h`, `LvrImplDejudderState.h`, `LvrImplVectorEngineState.h` | one `// VPV-HOOK` line each, at the SAME place in the `Impl` body the block stood | the VP-V state members and their alias references, verbatim (CC slice 12.4); same member order, so layout and construction order are unchanged |
| `LvrClassMembers.h` | one `// VPV-HOOK` line at the end of class `LibplaceboVideoRenderer` (private section, `LibplaceboVideoRenderer.h`) | the VP-V private member-function declarations of Bill's renderer class, moved verbatim (CC slice 12.3) |
| `LvrHostAccess.inl` | one `// VPV-HOOK` line right after the `Impl` struct | the eleven module `.inl` includes with the out-of-line `Impl` member bodies, same order, same place in the translation unit (CC slice 12.2) |

## Design goal, philosophy and decisions
- Goal: Bill's file keeps one line per fragment, so the re-graft carries one anchor instead of
  dozens (refs/112 s2 P2; owner end-state target 20-30 renderer lines, doc 91 A/H 2026-11-11 22:44;
  owner answer Q5 2026-11-21T09:44:08Z, lead21\owner-batch-2.md:21-26).
- Interim, not the end state (A20-CC ruling L2, 2026-11-21): every group in `LvrImplMembers.h`
  becomes free functions over `Vpv::HostAccess` by the end of CC-2, and the fragment then goes.
- Honesty rule (rule 19): the fragment is registered in the hook census as an Impl-extension
  fragment and every commit that moves lines here states the count ("lines moved to fragment").
- No data members here: moving a data member would change Impl's construction order.
