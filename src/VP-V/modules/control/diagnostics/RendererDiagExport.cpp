// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <vprenderer/LibplaceboVideoRenderer.h>
#include <VP-V/modules/control/diagnostics/DiagnosticsAdapter.h>

bool LibplaceboVideoRenderer::WriteDiagnosticHistory(
	VpDiagnosticHistorySink sink, void* context, int64_t referenceQpc) const
{
	// Report-a-problem: this module's rings, tagged "renderer" (VP diagnostics adapter).
	return VpDiagnostics::WriteRendererHistory(sink, context, referenceQpc);
}
