// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// =========================================================================
// VpvHostImpl.cpp — Primary VP-V Renderer Host Implementation TU (COR-01)
// =========================================================================
// Purpose:
//   Compiles LvrHostAccess.inl and all 12 VP-V host .inl modules completely
//   outside Bill's LibplaceboVideoRenderer.cpp translation unit, keeping
//   LibplaceboVideoRenderer.cpp's VP-V TU footprint minimal with zero
//   out-of-line Bill-class method definitions.
//
// Companion Host TUs (Phase 1a Split):
//   - src/VP-V/host/VpvHostStore.cpp   (authoritative maps, mutex, TLS, bridge
//                                       hooks, shader/cache helpers & test seams)
//   - src/VP-V/host/LvrHostTeardown.cpp (SCO-S-3 centralized 7-stage teardown
//                                        engine & lifecycle teardown hooks)
//
// TU Membership:
//   - Compiled STRICTLY into renderer DLLs (VPRenderer.dll / VPRendererBeta.dll)
//     via src/VP-V/build/VpvRendererCommon.items.props.
//   - NEVER compiled into VideoProcessor-Lib.lib.
// =========================================================================

#include <pch.h>

#include <VP-V/host/LvrHostInternal.h>

namespace
{
	// Bring shared VpvHostInternal utilities into TU scope for LvrHostAccess.inl
	// and its 12 included .inl files without polluting global namespace.
	using VpvHostInternal::AlphaSourceFormatKey;
	using VpvHostInternal::ClearSceneSeamDemand;
	using VpvHostInternal::IsNativeRgbUpload;
	using VpvHostInternal::LoadTestShaderCacheOverrideOnce;
	using VpvHostInternal::OriginalPathwayOf;
	using VpvHostInternal::PerformanceCounterNow;
	using VpvHostInternal::ReadUserShader;
	using VpvHostInternal::ResolveVerticalPictureAlignment;
	using VpvHostInternal::SaveTestShaderCacheOverride;
	using VpvHostInternal::SteadyClock;
}

#include <VP-V/host/LvrHostAccess.inl>
