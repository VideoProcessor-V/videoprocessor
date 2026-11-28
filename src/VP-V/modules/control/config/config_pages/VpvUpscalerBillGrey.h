// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Bill's Rendering page `upscaler` versus VP-V's hybrid upscaler (refs/123 N1.2 and N9 R5; audit 2026-11-28 B1; owner H
// 2026-11-10: Bill's pages stay his, his conflicting controls are GREYED with a pointer to the VP-V control, never moved
// or hidden; MEM vp-either-or-overlaps).
//
// While VP-V's hybrid upscale is on (adaptive_upscale = on) on the VP-V pathway, the SHARP branch of the hybrid IS
// libplacebo's main scaler, overridden from upscale_sharp (AdaptiveDownscaleStage::ApplyLight): Bill's `upscaler` does not
// act on those frames, so it is greyed with a pointer. Original pathway, or the hybrid off: Bill's key is his and untouched.
// The generic OnBillField seam only (no Bill line): ManagedBillGrey::OnBillField (VpvSection.cpp) applies it. UI thread only; C++17.

#include <VP-V/modules/control/config/config_pages/VpvQueueBillGrey.h>
#include <VideoProcessor-Config/ConfigPageHost.h>

#include <QString>
#include <QWidget>

namespace Vpv
{
	namespace UpscalerGreyDetail
	{
		inline QString PointerText()
		{
			return QStringLiteral("Overridden while the VP-V hybrid upscale is on: set the sharp branch on the VP-V page > "
				"Scaling > Sharp upscaler branch (upscale_sharp)");
		}

		// Pure (tests): Bill's `upscaler` is greyed on the VP-V pathway while adaptive_upscale is on.
		inline bool ShouldGrey(bool originalPathway, const QString& adaptiveUpscale)
		{
			return !originalPathway && adaptiveUpscale.trimmed().compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0;
		}
	}

	// The grey itself runs inside ManagedBillGrey::OnBillField (VpvSection.cpp, already registered: no new provider and no
	// function body in a Bill translation unit, tools/check_hook_gating.py tu).
}
