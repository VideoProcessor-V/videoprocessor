// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Config editor: what an unset VP-V key in a Rendering profile shows. Moved out of Bill's
// ConfigEditorWindow.cpp in the v1.4.02 merge (rehearsal c-list C4); the editor keeps one call
// site after Bill's RenderingBuiltInDefault. Qt only.

#include <QByteArray>
#include <QString>

// The editor's other CEW-only helpers (P9: sandbox switch, clamp/snap, GLSL //!PARAM reader, ...) ride on this
// header, the one VP-V helper include of ConfigEditorWindow.cpp, so that file gains no include line.
// Non-CEW translation units (VpvSection.cpp, VpvConfigTests.cpp) define VPV_RENDERING_DEFAULTS_PURE to read
// only the inline default/key tables without pulling non-inline ConfigEditorWindow member definitions.
#ifndef VPV_RENDERING_DEFAULTS_PURE
#include <VP-V/modules/control/config/editor/Helpers.h>
#include <VP-V/modules/control/config/editor/Migrations.h>   // the VP-only load-time migrations (P9 row a)
#include <VP-V/modules/control/config/editor/ApplyEffects.h>   // the VP-only apply/save effects (P9 row d)
#endif

#include <algorithm>
#include <cstring>
#include <iterator>
#include <utility>

namespace Vpv
{
// Implemented out-of-line in VpvSection.cpp (keeps ConfigEditorWindow.cpp TU declaration-only).
bool IsVpvOnlyKey(const QString& key);
bool IsVpvChoiceKey(const QString& key);
bool VpvRenderingDefault(const QString& key, QString& out);
}
