// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// =========================================================================
// VpvHostImpl.cpp — VP-V Renderer Host Umbrella TU (COR-01 / Phases 1a-5)
// =========================================================================
// Purpose:
//   Retained as a thin umbrella TU after Phases 1a-5 split the former
//   5,980-line LvrHostAccess.inl into 7 focused, parallel-compiled host TUs
//   outside Bill's LibplaceboVideoRenderer.cpp:
//     - src/VP-V/host/VpvHostStore.cpp              (authoritative maps, mutex, TLS, hooks & S3 params)
//     - src/VP-V/host/LvrHostTeardown.cpp           (SCO-S-3 centralized 7-stage teardown engine)
//     - src/VP-V/host/LvrHostSubsystemBridges.cpp   (ImplState subsystem bridges + 3 .inl bodies)
//     - src/VP-V/host/LvrHostSettingsAndPathway.cpp (settings/sidecar load, rules, GPU init & build hooks)
//     - src/VP-V/host/LvrHostIngressAndQueue.cpp    (S1 ingress/conversion, S2 RenderLoop + 4 .inl bodies)
//     - src/VP-V/host/LvrHostRenderEntrance.cpp     (S3/S4/S5 upload, scene, entrance, draw/present + 4 .inl)
//     - src/VP-V/host/LvrHostStatusAndDiagnostics.cpp (status/diagnostics/HDR-veto + StatusMethods.inl)
//
// TU Membership:
//   - Compiled STRICTLY into renderer DLLs (VPRenderer.dll / VPRendererBeta.dll)
//     via src/VP-V/build/VpvRendererCommon.items.props.
//   - NEVER compiled into VideoProcessor-Lib.lib.
// =========================================================================

#include <pch.h>

#include <VP-V/host/LvrHostAccess.inl>
