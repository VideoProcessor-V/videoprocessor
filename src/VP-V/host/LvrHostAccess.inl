// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// =========================================================================
// LvrHostAccess.inl — Architectural Index (Split Completed: Phases 1a-5)
// =========================================================================
// All VpvHostAccess, ImplState, and RendererState out-of-line bodies have been
// split out of this former 5,980-line mega-file into focused, parallel-compiled
// renderer-DLL translation units registered in src/VP-V/build/VpvRendererCommon.items.props:
//
//   1. src/VP-V/host/LvrHostInternal.h             — Shared preamble, pure helpers & S3-params decls
//   2. src/VP-V/host/VpvHostStore.cpp              — Authoritative maps, mutex, TLS, hooks & test seams
//   3. src/VP-V/host/LvrHostTeardown.cpp           — SCO-S-3 centralized 7-stage teardown engine
//   4. src/VP-V/host/LvrHostSubsystemBridges.cpp   — ImplState subsystem bridges + VectorEngineEstimate /
//                                                    DejudderPolicyRunner / CaptureImpl .inls
//   5. src/VP-V/host/LvrHostSettingsAndPathway.cpp — Settings/sidecar load, rules, GPU init & build hooks
//   6. src/VP-V/host/LvrHostIngressAndQueue.cpp    — S1 ingress/conversion, S2 RenderLoop lookahead/plan,
//                                                    queue/reset hooks + Ingress/TimedFile/Queue .inls
//   7. src/VP-V/host/LvrHostRenderEntrance.cpp     — S3/S4/S5 upload, scene, entrance, draw & present +
//                                                    PhaseTimeline / CoreSegments / Entrance* .inls
//   8. src/VP-V/host/LvrHostStatusAndDiagnostics.cpp — Status/diagnostics/HDR-veto + StatusMethods.inl
//
// See src/VP-V/host/README.md for the full thread-affinity & teardown contract.
// Zero edits to Bill-owned files; compiled strictly into VPRenderer.dll & VPRendererBeta.dll.
// =========================================================================
