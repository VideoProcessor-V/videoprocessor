// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <VP-V/host/VpvLvrSeam.h>
#include <VP-V/modules/control/diagnostics/DiagnosticsAdapter.h>

bool VpvHostAccess::WriteDiagnosticHistory(
	const LibplaceboVideoRenderer&,
	VpDiagnosticHistorySink sink,
	void* context,
	int64_t referenceQpc)
{
	// Report-a-problem: this module's rings, tagged "renderer" (VP diagnostics adapter).
	return VpDiagnostics::WriteRendererHistory(sink, context, referenceQpc);
}
